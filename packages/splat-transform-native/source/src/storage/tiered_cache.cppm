module;
#if defined(_WIN32)
#include <malloc.h>
#endif

export module splat_transform.storage.tiered_cache;

import std;
import splat_transform.third_party.unordered_dense;
import splat_transform.utility;
import splat_transform.storage.schema;
import splat_transform.storage.memory_budget;
import splat_transform.storage.scratch_store;

namespace splat_transform::storage {

export struct TieredCacheConfig {
    // std::nullopt => default 80% of query_system_memory().available_physical_bytes
    // 0 => Unlimited / Pure In-Memory Mode (zero disk eviction, zero temp files)
    // > 0 => budgeted two-level RAM + Disk cache
    std::optional<uint64_t> memory_limit_bytes = std::nullopt;
    std::filesystem::path cache_dir; // empty => OS temp directory
};

export struct TieredCacheStats {
    uint64_t memory_limit_bytes = 0;
    uint64_t l1_resident_bytes = 0;
    uint64_t l2_allocated_disk_bytes = 0;
    uint64_t l2_bytes_written = 0;
    uint64_t l2_bytes_read = 0;
    uint64_t page_fault_reads = 0;
    uint64_t page_evictions = 0;
};

export struct PageControlBlock;
export class TieredCache;
export class ScopedCacheScope;

inline constexpr size_t FRAME_ALIGNMENT = 64;
inline constexpr size_t NUM_SHARDS = 64;
inline constexpr size_t EVICT_BATCH_LIMIT = 4;
inline constexpr size_t PARALLEL_EVICT_BATCH_LIMIT = 64;

inline constexpr uint64_t STATE_MASK = 0x7ULL;
inline constexpr uint64_t DIRTY_BIT = 1ULL << 3;
inline constexpr uint64_t REF_BIT = 1ULL << 4;
inline constexpr uint64_t TIER_SHIFT = 5;
inline constexpr uint64_t TIER_MASK = 0x3ULL << TIER_SHIFT;
inline constexpr uint64_t IN_CLOCK_BIT = 1ULL << 7;
inline constexpr uint64_t PIN_SHIFT = 8;
inline constexpr uint64_t PIN_ONE = 1ULL << PIN_SHIFT;
inline constexpr uint64_t PIN_MASK = 0xFFFFFFFFULL << PIN_SHIFT;

enum class PageState : uint64_t {
    Prototype = 0,
    Resident = 1,
    Evicted = 2,
    Transitioning = 3
};

constexpr PageState get_state(uint64_t word) noexcept {
    return static_cast<PageState>(word & STATE_MASK);
}

constexpr uint64_t set_state(uint64_t word, PageState st) noexcept {
    return (word & ~STATE_MASK) | std::to_underlying(st);
}

constexpr ResidencyTier get_tier(uint64_t word) noexcept {
    return static_cast<ResidencyTier>((word & TIER_MASK) >> TIER_SHIFT);
}

constexpr uint64_t set_tier(uint64_t word, ResidencyTier tier) noexcept {
    return (word & ~TIER_MASK) | (static_cast<uint64_t>(std::to_underlying(tier)) << TIER_SHIFT);
}

constexpr uint64_t get_pin_count(uint64_t word) noexcept {
    return (word & PIN_MASK) >> PIN_SHIFT;
}

std::byte* alloc_aligned_frame(size_t byte_size) {
    const size_t alloc_size = align_up(std::max(byte_size, FRAME_ALIGNMENT), FRAME_ALIGNMENT);
    void* ptr = nullptr;
#if defined(_WIN32)
    ptr = _aligned_malloc(alloc_size, FRAME_ALIGNMENT);
#else
    ptr = std::aligned_alloc(FRAME_ALIGNMENT, alloc_size);
#endif
    if (ptr == nullptr) {
        throw std::bad_alloc();
    }
    return static_cast<std::byte*>(ptr);
}

void free_aligned_frame(std::byte* ptr) noexcept {
    if (ptr == nullptr) {
        return;
    }
#if defined(_WIN32)
    _aligned_free(ptr);
#else
    std::free(ptr);
#endif
}

struct AlignedFrameDeleter {
    void operator()(const std::byte* ptr) const noexcept {
        free_aligned_frame(const_cast<std::byte*>(ptr));
    }
};

struct ShardEntry {
    std::weak_ptr<PageControlBlock> weak;
    PageControlBlock* raw = nullptr;
};

struct alignas(64) EvictionShard {
    std::mutex mutex;
    std::vector<ShardEntry> ring;
    size_t hand = 0;
};

struct SingleColProtoKey {
    size_t frame_bytes = 0;
    size_t col_offset = 0;
    size_t elem_size = 0;
    size_t elem_count = 0;
    uint64_t default_u64 = 0;

    bool operator==(const SingleColProtoKey&) const = default;
};

struct SingleColProtoKeyHash {
    using is_avalanching = void;

    uint64_t operator()(const SingleColProtoKey& k) const noexcept {
        uint64_t h = ankerl::unordered_dense::hash<uint64_t> {}(static_cast<uint64_t>(k.frame_bytes));
        auto mix = [&](uint64_t v) noexcept {
            h = ankerl::unordered_dense::hash<uint64_t> {}(h ^ (v + 0x9e3779b97f4a7c15ULL));
        };
        mix(static_cast<uint64_t>(k.col_offset));
        mix(static_cast<uint64_t>(k.elem_size));
        mix(static_cast<uint64_t>(k.elem_count));
        mix(k.default_u64);
        return h;
    }
};

struct CacheState {
    MemoryBudget budget;
    ScratchStore scratch;
    const bool pure_in_memory = false;
    std::array<EvictionShard, NUM_SHARDS> shards;
    std::atomic<uint32_t> next_page_shard { 0 };
    std::atomic<uint32_t> next_evict_shard { 0 };
    std::array<std::atomic<int64_t>, 4> tier_resident_counts {};
    std::atomic<uint64_t> page_fault_reads { 0 };
    std::atomic<uint64_t> page_evictions { 0 };
    std::atomic<uint64_t> prepin_claimed_bytes { 0 };

    std::shared_mutex proto_mutex;
    ankerl::unordered_dense::map<size_t, std::weak_ptr<const std::byte[]>> zero_prototypes;
    ankerl::unordered_dense::map<SingleColProtoKey, std::weak_ptr<const std::byte[]>, SingleColProtoKeyHash>
        single_col_prototypes;

    CacheState(uint64_t limit_bytes, std::filesystem::path cache_dir);
};

export struct PageControlBlock : public std::enable_shared_from_this<PageControlBlock> {
    std::shared_ptr<CacheState> cache_state;
    size_t page_byte_size = 0;
    uint32_t capacity_rows = 0;
    uint32_t shard_index = 0;
    uint32_t shard_slot_index =
        std::numeric_limits<uint32_t>::max(); // Protected by cache_state->shards[shard_index].mutex

    std::shared_ptr<const std::byte[]> prototype_frame;
    std::byte* frame = nullptr;
    DiskExtent disk_extent {};

    std::atomic<uint32_t> table_refs { 0 }; // Logical TieredTable owners (never incremented by leases or eviction)
    std::atomic<uint64_t> state_word { 0 };
    std::mutex transition_mutex;
    std::condition_variable transition_cv;

    PageControlBlock(
        std::shared_ptr<CacheState> state,
        size_t byte_size,
        uint32_t cap_rows,
        uint32_t shard_idx,
        ResidencyTier initial_tier,
        std::shared_ptr<const std::byte[]> proto
    ) noexcept
        : cache_state(std::move(state)),
          page_byte_size(byte_size),
          capacity_rows(cap_rows),
          shard_index(shard_idx),
          prototype_frame(std::move(proto)),
          state_word(set_tier(std::to_underlying(PageState::Prototype), initial_tier)) {}

    ~PageControlBlock() noexcept;
};

void update_tier_count(CacheState& state, ResidencyTier old_tier, ResidencyTier new_tier) noexcept {
    if (old_tier == new_tier) {
        return;
    }
    // Increment destination before decrementing source so lower-tier scans never see a spurious zero.
    state.tier_resident_counts[std::to_underlying(new_tier)].fetch_add(1, std::memory_order_relaxed);
    state.tier_resident_counts[std::to_underlying(old_tier)].fetch_sub(1, std::memory_order_relaxed);
}

void remove_from_shard_locked(EvictionShard& shard, uint32_t slot) {
    const size_t last_idx = shard.ring.size() - 1;
    PageControlBlock* removed = shard.ring[slot].raw;
    if (slot != last_idx) {
        shard.ring[slot] = std::move(shard.ring[last_idx]);
        shard.ring[slot].raw->shard_slot_index = slot;
    }
    shard.ring.pop_back();
    removed->shard_slot_index = std::numeric_limits<uint32_t>::max();
    if (shard.hand >= shard.ring.size()) {
        shard.hand = 0;
    }
}

void register_in_shard(CacheState& state, PageControlBlock& page) {
    if (state.pure_in_memory) {
        return;
    }
    auto& shard = state.shards[page.shard_index];
    std::lock_guard lock(shard.mutex);
    if (page.shard_slot_index == std::numeric_limits<uint32_t>::max()) {
        page.shard_slot_index = static_cast<uint32_t>(shard.ring.size());
        shard.ring.push_back(ShardEntry { page.weak_from_this(), &page });
    }
}

void remove_from_shard(CacheState& state, PageControlBlock& page) noexcept {
    if (state.pure_in_memory) {
        return;
    }
    auto& shard = state.shards[page.shard_index];
    std::lock_guard lock(shard.mutex);
    if (page.shard_slot_index != std::numeric_limits<uint32_t>::max()) {
        remove_from_shard_locked(shard, page.shard_slot_index);
    }
}

PageControlBlock::~PageControlBlock() noexcept {
    if (this->cache_state) {
        remove_from_shard(*this->cache_state, *this);
        const uint64_t word = this->state_word.load(std::memory_order_acquire);
        if (this->frame != nullptr) {
            if (get_state(word) == PageState::Resident) {
                this->cache_state->tier_resident_counts[std::to_underlying(get_tier(word))].fetch_sub(
                    1, std::memory_order_relaxed
                );
            }
            free_aligned_frame(this->frame);
            this->frame = nullptr;
            this->cache_state->budget.release_cache_bytes(this->page_byte_size);
        }
        if (this->disk_extent.valid()) {
            this->cache_state->scratch.free_extent(this->disk_extent);
            this->disk_extent = {};
        }
    } else if (this->frame != nullptr) {
        free_aligned_frame(this->frame);
        this->frame = nullptr;
    }
}

void restore_claimed_page(CacheState& state, PageControlBlock& page, uint64_t previous_word) noexcept {
    try {
        register_in_shard(state, page);
    } catch (...) {
        // Best-effort re-registration on error recovery.
    }
    ResidencyTier restored_tier = get_tier(previous_word);
    {
        std::lock_guard lock(page.transition_mutex);
        uint64_t cur = page.state_word.load(std::memory_order_relaxed);
        while (true) {
            restored_tier = get_tier(cur);
            uint64_t restored = set_tier(std::to_underlying(PageState::Resident), restored_tier) | IN_CLOCK_BIT;
            if ((previous_word & DIRTY_BIT) != 0) {
                restored |= DIRTY_BIT;
            }
            if (page.state_word.compare_exchange_weak(
                    cur, restored, std::memory_order_release, std::memory_order_relaxed
                )) {
                break;
            }
        }
    }
    state.tier_resident_counts[std::to_underlying(restored_tier)].fetch_add(1, std::memory_order_relaxed);
    page.transition_cv.notify_all();
}

uint64_t evict_claimed_page(CacheState& state, PageControlBlock& page, uint64_t claimed_word) {
    const bool is_dirty = (claimed_word & DIRTY_BIT) != 0;
    const bool has_disk = page.disk_extent.valid();

    if (is_dirty || !has_disk) {
        try {
            const DiskExtent new_extent = state.scratch.write_page(
                std::span<const std::byte>(page.frame, page.page_byte_size), page.disk_extent
            );
            page.disk_extent = new_extent;
        } catch (...) {
            restore_claimed_page(state, page, claimed_word);
            throw;
        }
    }

    free_aligned_frame(page.frame);
    page.frame = nullptr;
    state.budget.release_cache_bytes(page.page_byte_size);
    state.page_evictions.fetch_add(1, std::memory_order_relaxed);

    {
        std::lock_guard lock(page.transition_mutex);
        // Preserve any concurrent update_page_tier applied while Transitioning.
        uint64_t cur = page.state_word.load(std::memory_order_relaxed);
        while (true) {
            const uint64_t next = set_tier(std::to_underlying(PageState::Evicted), get_tier(cur));
            if (page.state_word.compare_exchange_weak(
                    cur, next, std::memory_order_release, std::memory_order_relaxed
                )) {
                break;
            }
        }
    }
    page.transition_cv.notify_all();
    return static_cast<uint64_t>(page.page_byte_size);
}

struct ClaimedVictim {
    std::shared_ptr<PageControlBlock> page;
    uint64_t claimed_word = 0;
};

uint64_t evict_bytes_impl(
    CacheState& state,
    uint64_t target_bytes_to_free,
    bool stop_when_within_budget = false,
    bool parallel_writeback = false
) {
    if (target_bytes_to_free == 0 || state.budget.is_unlimited()) {
        return 0;
    }

    uint64_t total_freed = 0;
    const uint32_t start_shard = state.next_evict_shard.fetch_add(1, std::memory_order_relaxed) & (NUM_SHARDS - 1);
    const bool use_parallel = parallel_writeback && !utility::threading::default_pool().owns_current_thread();
    const size_t batch_limit = use_parallel ? PARALLEL_EVICT_BATCH_LIMIT : EVICT_BATCH_LIMIT;

    auto needs_more_eviction = [&]() noexcept -> bool {
        if (!stop_when_within_budget) {
            return total_freed < target_bytes_to_free;
        }
        const uint64_t cur_limit = state.budget.limit_bytes();
        if (cur_limit == 0) {
            return false;
        }
        const uint64_t cur_used = state.budget.used_bytes();
        if (cur_used <= cur_limit) {
            return false;
        }
        const uint64_t actual_excess = cur_used - cur_limit;
        const uint64_t remaining = target_bytes_to_free > total_freed ? (target_bytes_to_free - total_freed) : 0;
        if (actual_excess < remaining) {
            target_bytes_to_free = total_freed + actual_excess;
        }
        return total_freed < target_bytes_to_free;
    };

    auto flush_victims = [&](std::vector<ClaimedVictim>& victims, uint64_t& round_freed) {
        if (victims.empty()) {
            return;
        }
        if (!use_parallel || victims.size() < 2) {
            for (size_t v = 0; v < victims.size(); ++v) {
                try {
                    const uint64_t evicted = evict_claimed_page(state, *victims[v].page, victims[v].claimed_word);
                    round_freed += evicted;
                    total_freed += evicted;
                } catch (...) {
                    for (size_t rem = v + 1; rem < victims.size(); ++rem) {
                        restore_claimed_page(state, *victims[rem].page, victims[rem].claimed_word);
                    }
                    victims.clear();
                    throw;
                }
            }
            victims.clear();
            return;
        }

        std::vector<uint8_t> handled;
        try {
            handled.assign(victims.size(), 0);
        } catch (...) {
            for (auto& victim : victims) {
                restore_claimed_page(state, *victim.page, victim.claimed_word);
            }
            victims.clear();
            throw;
        }

        std::atomic<uint64_t> batch_freed { 0 };
        std::atomic<bool> first_failed { false };
        std::mutex error_mutex;
        std::exception_ptr first_error;

        try {
            utility::threading::parallel_chunks(
                victims.size(),
                1,
                [&](size_t begin, size_t end) {
                    for (size_t v = begin; v < end; ++v) {
                        handled[v] = 1;
                        if (first_failed.load(std::memory_order_acquire)) {
                            restore_claimed_page(state, *victims[v].page, victims[v].claimed_word);
                            continue;
                        }
                        try {
                            const uint64_t evicted =
                                evict_claimed_page(state, *victims[v].page, victims[v].claimed_word);
                            batch_freed.fetch_add(evicted, std::memory_order_relaxed);
                        } catch (...) {
                            first_failed.store(true, std::memory_order_release);
                            std::lock_guard lock(error_mutex);
                            if (!first_error) {
                                first_error = std::current_exception();
                            }
                        }
                    }
                }
            );
        } catch (...) {
            for (size_t v = 0; v < victims.size(); ++v) {
                if (handled[v] == 0) {
                    restore_claimed_page(state, *victims[v].page, victims[v].claimed_word);
                }
            }
            victims.clear();
            throw;
        }

        const uint64_t freed_now = batch_freed.load(std::memory_order_relaxed);
        round_freed += freed_now;
        total_freed += freed_now;
        victims.clear();
        if (first_error) {
            std::rethrow_exception(first_error);
        }
    };

    for (uint8_t max_tier = 0; max_tier <= 3 && needs_more_eviction(); ++max_tier) {
        int64_t eligible_count = 0;
        for (uint8_t t = 0; t <= max_tier; ++t) {
            eligible_count += state.tier_resident_counts[t].load(std::memory_order_relaxed);
        }
        if (eligible_count <= 0) {
            continue;
        }

        bool cleared_ref_pass = false;
        while (needs_more_eviction()) {
            uint64_t round_freed = 0;
            bool round_cleared_ref = false;

            // Declared outside shard.mutex so PageControlBlock destructors and restore_claimed_page
            // never run under shard.mutex.
            std::vector<ClaimedVictim> victims;
            victims.reserve(batch_limit);
            struct UnflushedVictimsGuard {
                CacheState& state;
                std::vector<ClaimedVictim>& victims;
                bool active = true;
                ~UnflushedVictimsGuard() noexcept {
                    if (!this->active) {
                        return;
                    }
                    for (auto& victim : this->victims) {
                        restore_claimed_page(this->state, *victim.page, victim.claimed_word);
                    }
                    this->victims.clear();
                }
            } unflushed_guard { state, victims, true };

            uint64_t planned_bytes = 0;
            uint64_t remaining_need = target_bytes_to_free > total_freed ? (target_bytes_to_free - total_freed) : 0;

            for (size_t offset = 0; offset < NUM_SHARDS && needs_more_eviction(); ++offset) {
                if (victims.empty()) {
                    planned_bytes = 0;
                    remaining_need = target_bytes_to_free > total_freed ? (target_bytes_to_free - total_freed) : 0;
                }
                auto& shard = state.shards[(start_shard + offset) & (NUM_SHARDS - 1)];

                // Declared outside shard.mutex so PageControlBlock destructors never run under shard.mutex.
                std::vector<std::shared_ptr<PageControlBlock>> deferred_release;

                {
                    std::lock_guard lock(shard.mutex);
                    if (shard.ring.empty()) {
                        continue;
                    }
                    const size_t scan_budget = shard.ring.size();

                    for (size_t scanned = 0;
                        scanned < scan_budget && !shard.ring.empty() && victims.size() < batch_limit &&
                        planned_bytes < remaining_need;
                        ++scanned) {
                        if (shard.hand >= shard.ring.size()) {
                            shard.hand = 0;
                        }
                        const size_t idx = shard.hand;
                        PageControlBlock* raw = shard.ring[idx].raw;
                        uint64_t word = raw->state_word.load(std::memory_order_acquire);

                        if (get_state(word) != PageState::Resident) {
                            ++shard.hand;
                            continue;
                        }
                        if (get_pin_count(word) != 0 || std::to_underlying(get_tier(word)) > max_tier) {
                            ++shard.hand;
                            continue;
                        }
                        if ((word & REF_BIT) != 0) {
                            raw->state_word.fetch_and(~REF_BIT, std::memory_order_relaxed);
                            round_cleared_ref = true;
                            ++shard.hand;
                            continue;
                        }

                        auto sp = shard.ring[idx].weak.lock();
                        if (!sp) {
                            ++shard.hand;
                            continue;
                        }

                        // Re-check and claim eviction atomically (must still be Resident, unpinned, unreferenced).
                        const uint64_t transition_word = set_state(word, PageState::Transitioning) & ~IN_CLOCK_BIT;
                        if (raw->state_word.compare_exchange_strong(
                                word, transition_word, std::memory_order_acq_rel, std::memory_order_relaxed
                            )) {
                            state.tier_resident_counts[std::to_underlying(get_tier(word))].fetch_sub(
                                1, std::memory_order_relaxed
                            );
                            remove_from_shard_locked(shard, static_cast<uint32_t>(idx));
                            planned_bytes += static_cast<uint64_t>(raw->page_byte_size);
                            victims.push_back(ClaimedVictim { std::move(sp), word });
                            // Do not advance shard.hand because swap-and-pop placed an unvisited item at idx.
                        } else {
                            deferred_release.push_back(std::move(sp));
                            ++shard.hand;
                        }
                    }
                }

                deferred_release.clear();

                // Evict claimed victims completely outside all shard locks.
                if (!victims.empty() &&
                    (!use_parallel || victims.size() >= batch_limit || planned_bytes >= remaining_need)) {
                    unflushed_guard.active = false;
                    flush_victims(victims, round_freed);
                    unflushed_guard.active = true;
                    planned_bytes = 0;
                }
            }

            if (!victims.empty()) {
                unflushed_guard.active = false;
                flush_victims(victims, round_freed);
                unflushed_guard.active = true;
            }

            if (round_freed > 0) {
                cleared_ref_pass = false;
                continue;
            }
            if (round_cleared_ref && !cleared_ref_pass) {
                cleared_ref_pass = true;
                continue;
            }
            break;
        }
    }

    return total_freed;
}

CacheState::CacheState(uint64_t limit_bytes, std::filesystem::path cache_dir)
    : budget(
          limit_bytes,
          limit_bytes == 0
              ? MemoryBudget::EvictCallback {}
              : MemoryBudget::EvictCallback([this](uint64_t bytes_needed) -> uint64_t {
                    return evict_bytes_impl(*this, bytes_needed, true, true);
                })
      ),
      scratch(std::move(cache_dir), true, limit_bytes),
      pure_in_memory(limit_bytes == 0) {
    for (auto& count : this->tier_resident_counts) {
        count.store(0, std::memory_order_relaxed);
    }
}

void acquire_budget_for_frame(CacheState& state, size_t frame_bytes) {
    // Account frame bytes BEFORE allocation so concurrent faulting threads see each other's
    // pending frames and collectively evict to fit instead of spiking RAM above memoryLimit.
    state.budget.acquire_cache_bytes(frame_bytes);
    const uint64_t limit = state.budget.limit_bytes();
    if (limit == 0) {
        return;
    }
    try {
        for (int attempt = 0; attempt < 3; ++attempt) {
            const uint64_t used = state.budget.used_bytes();
            if (used <= limit) {
                return;
            }
            const uint64_t freed = evict_bytes_impl(state, used - limit, true);
            if (freed == 0) {
                // All remaining L1 frames are pinned; proceed to preserve 1-worker progress guarantee.
                return;
            }
        }
    } catch (...) {
        state.budget.release_cache_bytes(frame_bytes);
        throw;
    }
}

void fill_prototype_element(
    std::byte* dst, size_t element_size, size_t count, const std::array<std::byte, 8>& pattern
) {
    if (count == 0) {
        return;
    }
    if (element_size == 4) {
        uint32_t value = 0;
        std::memcpy(&value, pattern.data(), 4);
        std::fill_n(reinterpret_cast<uint32_t*>(dst), count, value);
    } else if (element_size == 1) {
        std::memset(dst, static_cast<int>(std::to_integer<unsigned char>(pattern[0])), count);
    } else {
        for (size_t i = 0; i < count; ++i) {
            std::memcpy(dst + i * element_size, pattern.data(), element_size);
        }
    }
}

template<typename PopulateFrame>
std::byte* fault_into_resident(
    CacheState& state,
    PageControlBlock& page,
    PageState revert_state,
    bool for_write,
    ResidencyTier effective_tier,
    PinHint hint,
    PopulateFrame&& populate_frame
) {
    std::byte* new_frame = nullptr;
    bool budget_acquired = false;
    try {
        acquire_budget_for_frame(state, page.page_byte_size);
        budget_acquired = true;
        new_frame = alloc_aligned_frame(page.page_byte_size);
        populate_frame(new_frame);
        page.frame = new_frame;
        register_in_shard(state, page);

        ResidencyTier published_tier = effective_tier;
        {
            std::lock_guard publish_lock(page.transition_mutex);
            // Preserve concurrent pin_count adjustments and concurrent update_page_tier changes
            // (promoting to effective_tier when faulting for write).
            const uint64_t clock_bit = state.pure_in_memory ? 0ULL : IN_CLOCK_BIT;
            uint64_t cur = page.state_word.load(std::memory_order_relaxed);
            while (true) {
                const ResidencyTier current_tier = get_tier(cur);
                published_tier = for_write ? std::max(current_tier, effective_tier) : current_tier;
                uint64_t published =
                    set_tier(set_state(cur + PIN_ONE, PageState::Resident), published_tier) | clock_bit;
                if (for_write) {
                    published |= DIRTY_BIT;
                } else {
                    published &= ~DIRTY_BIT;
                }
                if (hint == PinHint::Normal) {
                    published |= REF_BIT;
                }
                if (page.state_word.compare_exchange_weak(
                        cur, published, std::memory_order_release, std::memory_order_relaxed
                    )) {
                    break;
                }
            }
        }
        state.tier_resident_counts[std::to_underlying(published_tier)].fetch_add(1, std::memory_order_relaxed);
        page.transition_cv.notify_all();
        return new_frame;
    } catch (...) {
        if (page.frame != nullptr) {
            remove_from_shard(state, page);
            free_aligned_frame(page.frame);
            page.frame = nullptr;
        } else if (new_frame != nullptr) {
            free_aligned_frame(new_frame);
        }
        if (budget_acquired) {
            state.budget.release_cache_bytes(page.page_byte_size);
        }
        {
            std::lock_guard revert_lock(page.transition_mutex);
            uint64_t cur = page.state_word.load(std::memory_order_relaxed);
            while (!page.state_word.compare_exchange_weak(
                cur, set_state(cur, revert_state), std::memory_order_release, std::memory_order_relaxed
            )) {
            }
        }
        page.transition_cv.notify_all();
        throw;
    }
}

std::byte* pin_slow_path(
    CacheState& state,
    PageControlBlock& page,
    bool for_write,
    ResidencyTier effective_tier,
    bool overwrite_all,
    PinHint hint
) {
    std::unique_lock lock(page.transition_mutex);
    while (true) {
        uint64_t word = page.state_word.load(std::memory_order_acquire);
        const PageState st = get_state(word);

        if (st == PageState::Transitioning) {
            page.transition_cv.wait(lock, [&] {
                return get_state(page.state_word.load(std::memory_order_acquire)) != PageState::Transitioning;
            });
            continue;
        }

        if (st == PageState::Resident) {
            const ResidencyTier old_tier = get_tier(word);
            uint64_t next = set_tier(word + PIN_ONE, effective_tier);
            if (for_write) {
                next |= DIRTY_BIT;
            }
            if (hint == PinHint::Normal) {
                next |= REF_BIT;
            }
            if (page.state_word.compare_exchange_weak(
                    word, next, std::memory_order_acquire, std::memory_order_relaxed
                )) {
                update_tier_count(state, old_tier, effective_tier);
                return page.frame;
            }
            continue;
        }

        if (st == PageState::Prototype) {
            if (!for_write) {
                const uint64_t next = set_tier(word + PIN_ONE, effective_tier);
                if (page.state_word.compare_exchange_weak(
                        word, next, std::memory_order_acquire, std::memory_order_relaxed
                    )) {
                    return const_cast<std::byte*>(page.prototype_frame.get());
                }
                continue;
            }

            const uint64_t transition_word = set_state(word, PageState::Transitioning);
            if (!page.state_word.compare_exchange_weak(
                    word, transition_word, std::memory_order_acq_rel, std::memory_order_relaxed
                )) {
                continue;
            }
            lock.unlock();

            return fault_into_resident(
                state, page, PageState::Prototype, true, effective_tier, hint,
                [&](std::byte* new_frame) {
                    if (!overwrite_all) {
                        if (page.prototype_frame) {
                            std::memcpy(new_frame, page.prototype_frame.get(), page.page_byte_size);
                        } else {
                            std::memset(new_frame, 0, page.page_byte_size);
                        }
                    }
                }
            );
        }

        // st == PageState::Evicted
        const uint64_t transition_word = set_state(word, PageState::Transitioning);
        if (!page.state_word.compare_exchange_weak(
                word, transition_word, std::memory_order_acq_rel, std::memory_order_relaxed
            )) {
            continue;
        }
        const DiskExtent extent = page.disk_extent;
        lock.unlock();

        return fault_into_resident(
            state, page, PageState::Evicted, for_write, effective_tier, hint,
            [&](std::byte* new_frame) {
                if (!(for_write && overwrite_all)) {
                    state.scratch.read_page(extent, std::span<std::byte>(new_frame, page.page_byte_size));
                    state.page_fault_reads.fetch_add(1, std::memory_order_relaxed);
                }
            }
        );
    }
}

std::shared_ptr<const std::byte[]> get_or_create_zero_prototype(CacheState& cs, size_t byte_size) {
    const size_t clamped_size = std::max(byte_size, FRAME_ALIGNMENT);
    {
        std::shared_lock lock(cs.proto_mutex);
        if (const auto it = cs.zero_prototypes.find(clamped_size); it != cs.zero_prototypes.end()) {
            if (auto existing = it->second.lock()) {
                return existing;
            }
        }
    }
    std::byte* raw = alloc_aligned_frame(clamped_size);
    std::memset(raw, 0, clamped_size);
    std::shared_ptr<const std::byte[]> frame(static_cast<const std::byte*>(raw), AlignedFrameDeleter {});
    {
        std::unique_lock lock(cs.proto_mutex);
        if (const auto it = cs.zero_prototypes.find(clamped_size); it != cs.zero_prototypes.end()) {
            if (auto existing = it->second.lock()) {
                return existing;
            }
        }
        cs.zero_prototypes[clamped_size] = frame;
    }
    return frame;
}

export class ScopedPrepinClaim {
public:
    ScopedPrepinClaim() noexcept = default;
    ScopedPrepinClaim(const ScopedPrepinClaim&) = delete;
    ScopedPrepinClaim& operator=(const ScopedPrepinClaim&) = delete;

    ScopedPrepinClaim(ScopedPrepinClaim&& other) noexcept
        : state_(std::move(other.state_)),
          bytes_(std::exchange(other.bytes_, 0)),
          claimed_(std::exchange(other.claimed_, false)) {}

    ScopedPrepinClaim& operator=(ScopedPrepinClaim&& other) noexcept {
        if (this != &other) {
            this->release();
            this->state_ = std::move(other.state_);
            this->bytes_ = std::exchange(other.bytes_, 0);
            this->claimed_ = std::exchange(other.claimed_, false);
        }
        return *this;
    }

    ~ScopedPrepinClaim() noexcept { this->release(); }

    void release() noexcept {
        if (this->state_ && this->bytes_ > 0) {
            this->state_->prepin_claimed_bytes.fetch_sub(this->bytes_, std::memory_order_acq_rel);
        }
        this->state_.reset();
        this->bytes_ = 0;
        this->claimed_ = false;
    }

    uint64_t bytes() const noexcept { return this->bytes_; }
    explicit operator bool() const noexcept { return this->claimed_; }

private:
    friend class TieredCache;
    ScopedPrepinClaim(std::shared_ptr<CacheState> state, uint64_t bytes, bool claimed) noexcept
        : state_(std::move(state)), bytes_(bytes), claimed_(claimed) {}

    std::shared_ptr<CacheState> state_;
    uint64_t bytes_ = 0;
    bool claimed_ = false;
};

struct ScopeEntry {
    const ScopedCacheScope* owner = nullptr;
    std::shared_ptr<TieredCache> cache;
};

struct ActiveCacheRegistry {
    std::mutex mutex;
    std::vector<ScopeEntry> stack;
    std::shared_ptr<TieredCache> default_cache;
};

ActiveCacheRegistry& active_cache_registry() {
    static ActiveCacheRegistry registry;
    return registry;
}

export class TieredCache {
public:
    explicit TieredCache(TieredCacheConfig config = {}) {
        const uint64_t limit = config.memory_limit_bytes.has_value()
                                   ? *config.memory_limit_bytes
                                   : parse_memory_limit_spec("", query_system_memory(), 0.80);
        this->state_ = std::make_shared<CacheState>(limit, std::move(config.cache_dir));
    }

    ~TieredCache() noexcept = default;

    TieredCache(const TieredCache&) = delete;
    TieredCache& operator=(const TieredCache&) = delete;

    // Process-wide active cache (set via ScopedCacheScope in pipeline::run, or lazy 80%-RAM default).
    static std::shared_ptr<TieredCache> current() {
        auto& registry = active_cache_registry();
        std::lock_guard lock(registry.mutex);
        if (!registry.stack.empty()) {
            return registry.stack.back().cache;
        }
        if (!registry.default_cache) {
            registry.default_cache = std::make_shared<TieredCache>(TieredCacheConfig {});
        }
        return registry.default_cache;
    }

    MemoryBudget& budget() noexcept { return this->state_->budget; }
    const MemoryBudget& budget() const noexcept { return this->state_->budget; }
    ScratchStore& scratch() noexcept { return this->state_->scratch; }

    TieredCacheStats stats() const noexcept {
        const auto& cs = *this->state_;
        return TieredCacheStats {
            .memory_limit_bytes = cs.budget.limit_bytes(),
            .l1_resident_bytes = cs.budget.cache_bytes(),
            .l2_allocated_disk_bytes = cs.scratch.allocated_disk_bytes(),
            .l2_bytes_written = cs.scratch.total_bytes_written(),
            .l2_bytes_read = cs.scratch.total_bytes_read(),
            .page_fault_reads = cs.page_fault_reads.load(std::memory_order_relaxed),
            .page_evictions = cs.page_evictions.load(std::memory_order_relaxed)
        };
    }

    // Atomically claims L1 prepin budget (up to 75% of memory_limit_bytes) while preserving
    // extra_working_bytes headroom above live compute reservations.
    ScopedPrepinClaim try_claim_prepin(uint64_t pin_bytes, uint64_t extra_working_bytes = 64ULL << 20) noexcept {
        if (!this->state_) {
            return {};
        }
        auto& cs = *this->state_;
        if (cs.pure_in_memory || cs.budget.is_unlimited() || pin_bytes == 0) {
            return ScopedPrepinClaim(nullptr, 0, true);
        }
        const uint64_t limit = cs.budget.limit_bytes();
        const uint64_t max_pinned_pool = (limit / 4) * 3 + ((limit % 4) * 3) / 4;
        if (pin_bytes > max_pinned_pool) {
            return {};
        }
        uint64_t cur = cs.prepin_claimed_bytes.load(std::memory_order_relaxed);
        while (true) {
            if (cur > max_pinned_pool - pin_bytes) {
                return {};
            }
            const uint64_t reserved = cs.budget.reserved_bytes();
            if (reserved >= limit || cur + pin_bytes > limit - reserved ||
                extra_working_bytes > limit - reserved - cur - pin_bytes) {
                return {};
            }
            if (cs.prepin_claimed_bytes.compare_exchange_weak(
                    cur, cur + pin_bytes, std::memory_order_acq_rel, std::memory_order_relaxed
                )) {
                return ScopedPrepinClaim(this->state_, pin_bytes, true);
            }
        }
    }

    // Evicts up to target_free_bytes of unpinned L1 frames across priority tiers (Archive -> Cold -> Warm -> Hot).
    uint64_t evict_bytes(uint64_t target_bytes_to_free) {
        return evict_bytes_impl(*this->state_, target_bytes_to_free, false, true);
    }

    void evict_if_over_budget() {
        auto& cs = *this->state_;
        if (cs.budget.is_unlimited()) {
            return;
        }
        const uint64_t limit = cs.budget.limit_bytes();
        const uint64_t used = cs.budget.used_bytes();
        if (used > limit) {
            evict_bytes_impl(cs, used - limit, true, true);
        }
    }

    static void evict_current_if_over_budget() {
        if (auto cache = TieredCache::current()) {
            cache->evict_if_over_budget();
        }
    }

    // Page lifecycle APIs used by TieredTable and PartitionLease.
    std::shared_ptr<const std::byte[]> build_prototype_frame(const PartitionPlan& plan, uint32_t capacity_rows = 0) {
        auto& cs = *this->state_;
        const uint32_t cap_rows = capacity_rows > 0 ? capacity_rows : plan.page_rows;
        const size_t byte_size = std::max(plan.frame_byte_size(cap_rows), FRAME_ALIGNMENT);

        if (!plan.has_non_zero_default) {
            return get_or_create_zero_prototype(cs, byte_size);
        }

        // Fast cached path for single non-zero SoA default column (e.g. WarmShape quat_w = 1.0f).
        size_t non_zero_idx = std::numeric_limits<size_t>::max();
        size_t non_zero_count = 0;
        if (plan.layout == AccessPattern::ColumnarSoA) {
            for (size_t f = 0; f < plan.fields.size(); ++f) {
                if (plan.fields[f].has_non_zero_default) {
                    non_zero_idx = f;
                    ++non_zero_count;
                }
            }
        }
        if (non_zero_count == 1) {
            const auto& binding = plan.fields[non_zero_idx];
            const auto default_u64 = std::bit_cast<uint64_t>(binding.default_bytes);
            const SingleColProtoKey key {
                .frame_bytes = byte_size,
                .col_offset = plan.column_byte_offset(non_zero_idx, cap_rows),
                .elem_size = binding.element_size,
                .elem_count = static_cast<size_t>(cap_rows) * static_cast<size_t>(binding.arity),
                .default_u64 = default_u64
            };
            {
                std::shared_lock lock(cs.proto_mutex);
                if (const auto it = cs.single_col_prototypes.find(key); it != cs.single_col_prototypes.end()) {
                    if (auto existing = it->second.lock()) {
                        return existing;
                    }
                }
            }
            std::byte* raw = alloc_aligned_frame(byte_size);
            std::shared_ptr<const std::byte[]> frame(static_cast<const std::byte*>(raw), AlignedFrameDeleter {});
            std::memset(raw, 0, byte_size);
            fill_prototype_element(raw + key.col_offset, key.elem_size, key.elem_count, binding.default_bytes);
            {
                std::unique_lock lock(cs.proto_mutex);
                if (const auto it = cs.single_col_prototypes.find(key); it != cs.single_col_prototypes.end()) {
                    if (auto existing = it->second.lock()) {
                        return existing;
                    }
                }
                cs.single_col_prototypes[key] = frame;
            }
            return frame;
        }

        // General non-zero default frame builder (multi-field SoA or RowMajorTuple).
        std::byte* raw = alloc_aligned_frame(byte_size);
        std::shared_ptr<const std::byte[]> frame(static_cast<const std::byte*>(raw), AlignedFrameDeleter {});
        std::memset(raw, 0, byte_size);
        const size_t rows = static_cast<size_t>(cap_rows);
        if (plan.layout == AccessPattern::RowMajorTuple) {
            std::vector<std::byte> row_template(plan.row_stride_bytes, std::byte { 0 });
            for (const auto& binding : plan.fields) {
                if (binding.has_non_zero_default) {
                    fill_prototype_element(
                        row_template.data() + binding.byte_offset_in_page, binding.element_size,
                        static_cast<size_t>(binding.arity), binding.default_bytes
                    );
                }
            }
            if (plan.row_stride_bytes > 0) {
                for (size_t row = 0; row < rows; ++row) {
                    std::memcpy(raw + row * plan.row_stride_bytes, row_template.data(), plan.row_stride_bytes);
                }
            }
        } else {
            for (size_t f = 0; f < plan.fields.size(); ++f) {
                const auto& binding = plan.fields[f];
                if (binding.has_non_zero_default) {
                    fill_prototype_element(
                        raw + plan.column_byte_offset(f, cap_rows), binding.element_size,
                        rows * static_cast<size_t>(binding.arity), binding.default_bytes
                    );
                }
            }
        }
        return frame;
    }

    std::shared_ptr<PageControlBlock> create_page(
        size_t page_byte_size,
        uint32_t capacity_rows,
        ResidencyTier tier,
        std::shared_ptr<const std::byte[]> prototype_frame
    ) {
        auto& cs = *this->state_;
        if (!prototype_frame) {
            prototype_frame = get_or_create_zero_prototype(cs, page_byte_size);
        }
        const uint32_t shard_idx = cs.next_page_shard.fetch_add(1, std::memory_order_relaxed) & (NUM_SHARDS - 1);
        return std::make_shared<PageControlBlock>(
            this->state_, page_byte_size, capacity_rows, shard_idx, tier, std::move(prototype_frame)
        );
    }

    static uint32_t page_capacity_rows(const PageControlBlock& page) noexcept { return page.capacity_rows; }
    static size_t page_byte_size(const PageControlBlock& page) noexcept { return page.page_byte_size; }

    static bool page_is_prototype(const PageControlBlock& page) noexcept {
        return get_state(page.state_word.load(std::memory_order_acquire)) == PageState::Prototype;
    }

    static const std::byte* page_prototype_data(const PageControlBlock& page) noexcept {
        return page.prototype_frame.get();
    }

    static std::shared_ptr<const std::byte[]> page_prototype_frame(const PageControlBlock& page) noexcept {
        return page.prototype_frame;
    }

    static void page_add_table_ref(PageControlBlock& page) noexcept {
        page.table_refs.fetch_add(1, std::memory_order_relaxed);
    }

    static void page_release_table_ref(PageControlBlock& page) noexcept {
        page.table_refs.fetch_sub(1, std::memory_order_acq_rel);
    }

    static uint32_t page_table_ref_count(const PageControlBlock& page) noexcept {
        return page.table_refs.load(std::memory_order_acquire);
    }

    const std::byte* pin_read(PageControlBlock& page, ResidencyTier effective_tier, PinHint hint) {
        auto& cs = *page.cache_state;
        uint64_t word = page.state_word.load(std::memory_order_acquire);
        while (true) {
            const auto st = get_state(word);
            if (st == PageState::Resident) {
                const ResidencyTier old_tier = get_tier(word);
                uint64_t next = set_tier(word + PIN_ONE, effective_tier);
                if (hint == PinHint::Normal) {
                    next |= REF_BIT;
                }
                if (page.state_word.compare_exchange_weak(
                        word, next, std::memory_order_acquire, std::memory_order_relaxed
                    )) {
                    update_tier_count(cs, old_tier, effective_tier);
                    return page.frame;
                }
            } else if (st == PageState::Prototype) {
                const uint64_t next = set_tier(word + PIN_ONE, effective_tier);
                if (page.state_word.compare_exchange_weak(
                        word, next, std::memory_order_acquire, std::memory_order_relaxed
                    )) {
                    return page.prototype_frame.get();
                }
            } else {
                return pin_slow_path(cs, page, false, effective_tier, false, hint);
            }
        }
    }

    std::byte* pin_write(PageControlBlock& page, ResidencyTier effective_tier, bool overwrite_all, PinHint hint) {
        auto& cs = *page.cache_state;
        uint64_t word = page.state_word.load(std::memory_order_acquire);
        while (get_state(word) == PageState::Resident) {
            const ResidencyTier old_tier = get_tier(word);
            uint64_t next = set_tier(word + PIN_ONE, effective_tier) | DIRTY_BIT;
            if (hint == PinHint::Normal) {
                next |= REF_BIT;
            }
            if (page.state_word.compare_exchange_weak(
                    word, next, std::memory_order_acquire, std::memory_order_relaxed
                )) {
                update_tier_count(cs, old_tier, effective_tier);
                return page.frame;
            }
        }
        return pin_slow_path(cs, page, true, effective_tier, overwrite_all, hint);
    }

    void unpin(PageControlBlock& page, bool mark_dirty, PinHint hint) noexcept {
        auto& cs = *page.cache_state;
        const uint64_t limit = cs.budget.limit_bytes();
        const bool streaming_pressure =
            (hint == PinHint::Streaming) && (limit > 0) && (cs.budget.used_bytes() >= (limit / 5) * 4);

        uint64_t word = page.state_word.load(std::memory_order_relaxed);
        while (true) {
            const auto st = get_state(word);
            uint64_t next = get_pin_count(word) > 0 ? (word - PIN_ONE) : word;
            if (mark_dirty && st == PageState::Resident) {
                next |= DIRTY_BIT;
            }
            if (streaming_pressure) {
                next &= ~REF_BIT;
            } else if (hint == PinHint::Normal && st == PageState::Resident) {
                next |= REF_BIT;
            }
            if (page.state_word.compare_exchange_weak(
                    word, next, std::memory_order_release, std::memory_order_relaxed
                )) {
                return;
            }
        }
    }

    std::shared_ptr<PageControlBlock> clone_page_cow_target(PageControlBlock& source, ResidencyTier effective_tier) {
        auto cloned = this->create_page(
            source.page_byte_size, source.capacity_rows, effective_tier, source.prototype_frame
        );
        const uint64_t word = source.state_word.load(std::memory_order_acquire);
        if (get_state(word) == PageState::Prototype) {
            return cloned;
        }

        const std::byte* src_data = this->pin_read(source, effective_tier, PinHint::Normal);
        struct SourceUnpinGuard {
            TieredCache* cache;
            PageControlBlock* page;
            ~SourceUnpinGuard() noexcept { this->cache->unpin(*this->page, false, PinHint::Normal); }
        } src_guard { this, &source };

        if (src_data == source.prototype_frame.get()) {
            return cloned;
        }

        std::byte* dst_data = this->pin_write(*cloned, effective_tier, true, PinHint::Normal);
        std::memcpy(dst_data, src_data, source.page_byte_size);
        this->unpin(*cloned, true, PinHint::Normal);
        return cloned;
    }

    void update_page_tier(PageControlBlock& page, ResidencyTier new_tier) noexcept {
        auto& cs = *page.cache_state;
        uint64_t word = page.state_word.load(std::memory_order_relaxed);
        while (true) {
            const ResidencyTier old_tier = get_tier(word);
            if (old_tier == new_tier) {
                return;
            }
            const uint64_t next = set_tier(word, new_tier);
            if (page.state_word.compare_exchange_weak(
                    word, next, std::memory_order_acq_rel, std::memory_order_relaxed
                )) {
                if (get_state(word) == PageState::Resident) {
                    update_tier_count(cs, old_tier, new_tier);
                }
                return;
            }
        }
    }

private:
    std::shared_ptr<CacheState> state_;
};

// RAII process-wide active TieredCache scope (visible to main thread AND all ThreadPool workers).
export class ScopedCacheScope {
public:
    explicit ScopedCacheScope(std::shared_ptr<TieredCache> cache) {
        this->cache_ = cache ? std::move(cache) : std::make_shared<TieredCache>(TieredCacheConfig {});
        auto& registry = active_cache_registry();
        std::lock_guard lock(registry.mutex);
        registry.stack.push_back(ScopeEntry { this, this->cache_ });
    }

    explicit ScopedCacheScope(TieredCacheConfig config)
        : ScopedCacheScope(std::make_shared<TieredCache>(std::move(config))) {}

    ~ScopedCacheScope() noexcept {
        std::shared_ptr<TieredCache> dropped;
        {
            auto& registry = active_cache_registry();
            std::lock_guard lock(registry.mutex);
            for (size_t i = registry.stack.size(); i-- > 0;) {
                if (registry.stack[i].owner == this) {
                    dropped = std::move(registry.stack[i].cache);
                    registry.stack.erase(registry.stack.begin() + static_cast<std::ptrdiff_t>(i));
                    break;
                }
            }
        }
    }

    ScopedCacheScope(const ScopedCacheScope&) = delete;
    ScopedCacheScope& operator=(const ScopedCacheScope&) = delete;

    const std::shared_ptr<TieredCache>& cache() const noexcept { return this->cache_; }

private:
    std::shared_ptr<TieredCache> cache_;
};

export inline size_t bounded_page_workers(
    size_t work_items, uint64_t per_worker_bytes, const std::shared_ptr<TieredCache>& cache = {}
) {
    if (work_items <= 1) {
        return work_items;
    }
    const auto active_cache = cache ? cache : TieredCache::current();
    const size_t max_workers = std::min(work_items, utility::threading::default_pool().thread_count());
    return std::max(
        1uz,
        static_cast<size_t>(active_cache->budget().recommended_concurrency(
            per_worker_bytes, static_cast<uint32_t>(max_workers)
        ))
    );
}

export template<std::invocable<size_t> Fn>
void parallel_pages(
    size_t page_count, uint64_t per_worker_bytes, Fn&& fn, const std::shared_ptr<TieredCache>& cache = {}
) {
    if (page_count == 0) {
        return;
    }
    const size_t workers = bounded_page_workers(page_count, per_worker_bytes, cache);
    utility::threading::parallel_chunks(
        page_count, 1,
        [&](size_t begin, size_t end) {
            for (size_t page = begin; page < end; ++page) {
                fn(page);
            }
        },
        workers
    );
}

export inline std::vector<uint32_t> merge_page_selections(std::vector<std::vector<uint32_t>>& per_page) {
    if (per_page.size() == 1) {
        return std::move(per_page.front());
    }
    const size_t total = std::ranges::fold_left(
        per_page, 0uz, [](size_t sum, const std::vector<uint32_t>& chunk) noexcept { return sum + chunk.size(); }
    );
    std::vector<uint32_t> selected;
    selected.reserve(total);
    for (auto& chunk : per_page) {
        selected.append_range(chunk);
        std::vector<uint32_t>().swap(chunk);
    }
    return selected;
}

} // namespace splat_transform::storage
