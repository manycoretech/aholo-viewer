#include <storage/memory_budget.h>
#include <storage/schema.h>
#include <storage/scratch_store.h>
#include <storage/tiered_cache.h>
#include <storage/tiered_table.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#else
#include <unistd.h>
#endif

using namespace splat_transform::storage;

namespace {

void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

const void* page0_id(const TieredTable& table, size_t partition_index) noexcept {
    return table.share_page_block(partition_index, 0).get();
}

struct ScopedDirCleanup {
    std::filesystem::path path;
    ~ScopedDirCleanup() noexcept {
        if (!this->path.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(this->path, ec);
        }
    }
};

void test_memory_budget_and_spec_parsing() {
    const auto mem_info = query_system_memory();
    require(mem_info.total_physical_bytes > 0, "System total physical memory must be positive");
    require(mem_info.available_physical_bytes > 0, "System available physical memory must be positive");
    require(
        mem_info.available_physical_bytes <= mem_info.total_physical_bytes,
        "Available physical memory must not exceed total physical memory"
    );

    const uint64_t synthetic_total = 32ULL * 1024ULL * 1024ULL * 1024ULL; // 32 GiB total
    const uint64_t synthetic_avail = 10ULL * 1024ULL * 1024ULL * 1024ULL; // 10 GiB available
    const SystemMemoryInfo synthetic_mem {
        .total_physical_bytes = synthetic_total,
        .available_physical_bytes = synthetic_avail
    };

    // Hybrid Memory Percentage Rule:
    // - Empty spec defaults to 80% of available_physical_bytes (8 GiB).
    // - Explicit "%" scales total_physical_bytes (50% of 32 GiB = 16 GiB).
    const uint64_t default_80 = parse_memory_limit_spec("", synthetic_mem);
    require(default_80 == 8ULL * 1024ULL * 1024ULL * 1024ULL, "Empty spec must default to 80% of available memory");

    require(
        parse_memory_limit_spec("16G", synthetic_mem) == 16ULL * 1024ULL * 1024ULL * 1024ULL,
        "16G parse mismatch"
    );
    require(
        parse_memory_limit_spec("16GiB", synthetic_mem) == 16ULL * 1024ULL * 1024ULL * 1024ULL,
        "16GiB parse mismatch"
    );
    require(
        parse_memory_limit_spec("16GB", synthetic_mem) == 16ULL * 1024ULL * 1024ULL * 1024ULL,
        "16GB parse mismatch"
    );
    require(
        parse_memory_limit_spec("8192M", synthetic_mem) == 8192ULL * 1024ULL * 1024ULL,
        "8192M parse mismatch"
    );
    require(
        parse_memory_limit_spec("4MB") == 4ULL * 1024ULL * 1024ULL,
        "4MB 1-arg parse mismatch"
    );
    require(
        parse_memory_limit_spec(" 512kib ", synthetic_mem) == 512ULL * 1024ULL,
        "512kib parse mismatch"
    );
    require(
        parse_memory_limit_spec("536870912", synthetic_mem) == 536870912ULL,
        "Raw byte integer parse mismatch"
    );
    require(
        parse_memory_limit_spec("50%", synthetic_mem) == 16ULL * 1024ULL * 1024ULL * 1024ULL,
        "50% must scale total_physical_bytes (32 GiB -> 16 GiB)"
    );
    require(
        parse_memory_limit_spec("90%", synthetic_mem) == (synthetic_total * 9) / 10,
        "90% must scale total_physical_bytes"
    );
    require(
        parse_memory_limit_spec("50%", SystemMemoryInfo { 0, synthetic_avail }) == synthetic_avail / 2,
        "Percentage fallback when total_bytes == 0 must use available_bytes"
    );
    require(
        parse_memory_limit_spec("1.5G", synthetic_mem) == 1536ULL * 1024ULL * 1024ULL,
        "Fractional 1.5G parse mismatch"
    );
    require(
        parse_memory_limit_spec("12.5%", synthetic_mem) == 4ULL * 1024ULL * 1024ULL * 1024ULL,
        "Fractional 12.5% parse mismatch"
    );
    require(
        parse_memory_limit_spec(".5G", synthetic_mem) == 512ULL * 1024ULL * 1024ULL,
        "Leading-dot .5G parse mismatch"
    );

    // Explicit 0 (with no suffix or any byte/size suffix) means Unlimited / Pure In-Memory Mode.
    for (const std::string_view unlimited_spec : {
             "0", " 0 ", "0B", "0b", "0K", "0KB", "0KiB", "0M", "0MB", "0MiB", "0G", "0GB", "0GiB", "0T", "0TB",
             "0TiB", "0.0", "0.0GB", "0.0MB"
         }) {
        require(
            parse_memory_limit_spec(unlimited_spec, synthetic_mem) == 0,
            "Zero memory limit spec must parse to 0 (unlimited)"
        );
    }

    for (const std::string_view bad : {
             "0%", "0.0%", "-0", "-1G", "-10%", "0X", "0.0001B", "101%", "abc", "16X", "16G extra", ".", "1.2.3G",
             "999999999999999999999999999999G"
         }) {
        bool threw = false;
        try {
            (void)parse_memory_limit_spec(bad, synthetic_mem);
        } catch (const std::invalid_argument&) {
            threw = true;
        }
        if (!threw) {
            throw std::runtime_error("Malformed memory spec did not throw: " + std::string(bad));
        }
    }

    // MemoryBudget & ScopedReservation mechanics
    uint64_t requested_evict = 0;
    MemoryBudget budget(10ULL * 1024ULL * 1024ULL, [&](uint64_t bytes_needed) -> uint64_t {
        requested_evict += bytes_needed;
        budget.release_cache_bytes(bytes_needed);
        return bytes_needed;
    });
    budget.acquire_cache_bytes(6ULL * 1024ULL * 1024ULL);

    {
        auto r1 = budget.reserve_compute(6ULL * 1024ULL * 1024ULL);
        require(static_cast<bool>(r1), "Reservation should be active");
        require(requested_evict == 2ULL * 1024ULL * 1024ULL, "reserve_compute must trigger eviction for excess");
        require(budget.reserved_bytes() == 6ULL * 1024ULL * 1024ULL, "reserved_bytes mismatch");
        require(budget.cache_bytes() == 4ULL * 1024ULL * 1024ULL, "cache_bytes after eviction mismatch");

        r1.shrink_to(2ULL * 1024ULL * 1024ULL);
        require(r1.bytes() == 2ULL * 1024ULL * 1024ULL, "shrink_to did not update bytes");
        require(budget.reserved_bytes() == 2ULL * 1024ULL * 1024ULL, "shrink_to did not release delta");

        ScopedReservation r2 = std::move(r1);
        require(!static_cast<bool>(r1), "Moved-from reservation must be empty");
        require(r2.bytes() == 2ULL * 1024ULL * 1024ULL, "Moved-to reservation lost bytes");

        require(
            budget.recommended_concurrency(4ULL * 1024ULL * 1024ULL, 8) == 1,
            "recommended_concurrency did not bound workers under tight budget"
        );
        require(
            budget.recommended_concurrency(512ULL * 1024ULL, 8) == 8,
            "recommended_concurrency should allow max_workers when ample headroom exists"
        );
    }
    require(budget.reserved_bytes() == 0, "ScopedReservation destructor must release all compute bytes");
}

TableSchema make_splat_like_schema(uint32_t page_rows, uint32_t sh_arity) {
    TableSchema schema;
    schema.preferred_page_rows = page_rows;
    schema.fields = {
        FieldDesc { .name = "x", .type = ElementType::Float32, .arity = 1, .tier = ResidencyTier::Hot, .pattern = AccessPattern::ColumnarSoA, .partition_group = 0 },
        FieldDesc { .name = "y", .type = ElementType::Float32, .arity = 1, .tier = ResidencyTier::Hot, .pattern = AccessPattern::ColumnarSoA, .partition_group = 0 },
        FieldDesc { .name = "z", .type = ElementType::Float32, .arity = 1, .tier = ResidencyTier::Hot, .pattern = AccessPattern::ColumnarSoA, .partition_group = 0 },
        FieldDesc { .name = "alpha", .type = ElementType::Float32, .arity = 1, .tier = ResidencyTier::Hot, .pattern = AccessPattern::ColumnarSoA, .partition_group = 0 },

        FieldDesc { .name = "scale_x", .type = ElementType::Float32, .arity = 1, .tier = ResidencyTier::Warm, .pattern = AccessPattern::ColumnarSoA, .partition_group = 1 },
        FieldDesc { .name = "scale_y", .type = ElementType::Float32, .arity = 1, .tier = ResidencyTier::Warm, .pattern = AccessPattern::ColumnarSoA, .partition_group = 1 },
        FieldDesc { .name = "scale_z", .type = ElementType::Float32, .arity = 1, .tier = ResidencyTier::Warm, .pattern = AccessPattern::ColumnarSoA, .partition_group = 1 },
        FieldDesc { .name = "quat_x", .type = ElementType::Float32, .arity = 1, .tier = ResidencyTier::Warm, .pattern = AccessPattern::ColumnarSoA, .partition_group = 1 },
        FieldDesc { .name = "quat_y", .type = ElementType::Float32, .arity = 1, .tier = ResidencyTier::Warm, .pattern = AccessPattern::ColumnarSoA, .partition_group = 1 },
        FieldDesc { .name = "quat_z", .type = ElementType::Float32, .arity = 1, .tier = ResidencyTier::Warm, .pattern = AccessPattern::ColumnarSoA, .partition_group = 1 },
        FieldDesc { .name = "quat_w", .type = ElementType::Float32, .arity = 1, .tier = ResidencyTier::Warm, .pattern = AccessPattern::ColumnarSoA, .partition_group = 1 }.with_default<float>(1.0f),

        FieldDesc { .name = "red", .type = ElementType::Float32, .arity = 1, .tier = ResidencyTier::Warm, .pattern = AccessPattern::ColumnarSoA, .partition_group = 2 },
        FieldDesc { .name = "green", .type = ElementType::Float32, .arity = 1, .tier = ResidencyTier::Warm, .pattern = AccessPattern::ColumnarSoA, .partition_group = 2 },
        FieldDesc { .name = "blue", .type = ElementType::Float32, .arity = 1, .tier = ResidencyTier::Warm, .pattern = AccessPattern::ColumnarSoA, .partition_group = 2 },
    };
    if (sh_arity > 0) {
        schema.fields.push_back(FieldDesc {
            .name = "sh_rest",
            .type = ElementType::Float32,
            .arity = sh_arity,
            .tier = ResidencyTier::Cold,
            .pattern = AccessPattern::RowMajorTuple,
            .partition_group = 3
        });
    }
    return schema;
}

void test_layout_planner() {
    auto schema = make_splat_like_schema(50000, 45); // non-power-of-two rounds up to 65536
    const auto plan = LayoutPlan::compile(schema);
    require(plan.page_rows == 65536, "LayoutPlan must round page_rows to power of two");
    require(plan.page_shift == 16, "page_shift mismatch");
    require(plan.page_mask == 65535, "page_mask mismatch");
    require(plan.partitions.size() == 4, "Expected 4 partitions");

    for (const auto& part : plan.partitions) {
        require((part.page_byte_size % 4096) == 0, "Partition page_byte_size must be 4096-byte aligned");
        if (part.layout == AccessPattern::ColumnarSoA) {
            for (const auto& binding : part.fields) {
                require((binding.byte_offset_in_page % 64) == 0, "SoA column offset must be 64-byte aligned");
            }
        }
    }

    require(plan.partitions[0].row_stride_bytes == 16, "Partition 0 stride mismatch");
    require(plan.partitions[1].row_stride_bytes == 28, "Partition 1 stride mismatch");
    require(plan.partitions[1].has_non_zero_default, "Partition 1 must detect QuatW=1.0f non-zero default");
    require(plan.partitions[2].row_stride_bytes == 12, "Partition 2 stride mismatch");
    require(plan.partitions[3].row_stride_bytes == 180, "Partition 3 stride mismatch");
    require(!plan.partitions[0].has_non_zero_default, "Partition 0 has only zero defaults");

    // Default-constructed TieredTable must return a valid empty LayoutPlan.
    TieredTable empty_table;
    require(empty_table.layout().partitions.empty(), "Default TieredTable layout must have 0 partitions");
    require(empty_table.page_rows() == 65536 && empty_table.page_shift() == 16, "Default TieredTable page geometry mismatch");
}

void test_lazy_prototype_and_non_zero_defaults() {
    auto cache = std::make_shared<TieredCache>(TieredCacheConfig {
        .memory_limit_bytes = 64ULL * 1024ULL * 1024ULL,
        .cache_dir = {}
    });

    // 2,000,000 rows (~472 MB if materialized) must consume 0 L1 RAM and 0 disk files on creation & read!
    auto schema = make_splat_like_schema(65536, 45);
    TieredTable table(schema, 2000000, cache);

    const auto stats_before = cache->stats();
    require(stats_before.l1_resident_bytes == 0, "Unmaterialized table must consume 0 L1 RAM");
    require(stats_before.l2_allocated_disk_bytes == 0, "Unmaterialized table must consume 0 L2 disk");
    require(!cache->scratch().has_backing_file(), "Scratch backing file must not open before spill");

    for (size_t page = 0; page < table.page_count(); ++page) {
        auto hot = table.pin_read_partition(0, page);
        auto shape = table.pin_read_partition(1, page);
        auto sh = table.pin_read_partition(3, page);

        const auto xs = hot.column<float>(0);
        const auto qx = shape.column<float>(3);
        const auto qw = shape.column<float>(6);
        const auto sh_vals = sh.tuples<float>();
        require(xs.size() == table.page_valid_rows(page), "Hot column size mismatch");
        require(qw.size() == table.page_valid_rows(page), "QuatW column size mismatch");
        require(sh_vals.size() == table.page_valid_rows(page) * 45, "SH tuple span size mismatch");

        require(xs.front() == 0.0f && xs.back() == 0.0f, "Default X must be 0.0f");
        require(qx.front() == 0.0f && qx.back() == 0.0f, "Default QuatX must be 0.0f");
        require(qw.front() == 1.0f && qw.back() == 1.0f, "Default QuatW must be 1.0f");
        require(sh_vals.front() == 0.0f && sh_vals.back() == 0.0f, "Default SH must be 0.0f");
    }

    const auto stats_after_reads = cache->stats();
    require(stats_after_reads.l1_resident_bytes == 0, "Reading prototype pages must consume 0 L1 RAM");
    require(!cache->scratch().has_backing_file(), "Reading prototype pages must not touch disk");

    // Mutate only 1 element in partition 1 page 0; untouched defaults must remain 1.0f.
    {
        auto shape_w = table.pin_write_partition(1, 0, false);
        shape_w.column<float>(0)[42] = 3.5f;
    }
    require(
        cache->stats().l1_resident_bytes == table.layout().partitions[1].page_byte_size,
        "Writing 1 page must materialize only that 1 page"
    );
    {
        auto shape_r = table.pin_read_partition(1, 0);
        require(shape_r.column<float>(0)[42] == 3.5f, "Written scale_x not persisted");
        require(shape_r.column<float>(6)[42] == 1.0f, "Untouched QuatW default lost on materialization");
        require(shape_r.column<float>(6)[0] == 1.0f, "Row 0 QuatW default lost on materialization");
    }

    // Verify RowMajorTuple non-zero defaults as well.
    TableSchema tuple_schema;
    tuple_schema.preferred_page_rows = 1024;
    tuple_schema.fields = {
        FieldDesc { .name = "a", .type = ElementType::Float32, .arity = 2, .tier = ResidencyTier::Warm, .pattern = AccessPattern::RowMajorTuple, .partition_group = 0 }.with_default<float>(2.5f),
        FieldDesc { .name = "b", .type = ElementType::Float32, .arity = 1, .tier = ResidencyTier::Warm, .pattern = AccessPattern::RowMajorTuple, .partition_group = 0 }.with_default<float>(-7.0f)
    };
    TieredTable tuple_table(tuple_schema, 1500, cache);
    {
        auto lease = tuple_table.pin_read_partition(0, 1);
        const auto vals = lease.tuples<float>();
        require(vals.size() == 476 * 3, "Tuple tail page size mismatch");
        require(vals[0] == 2.5f && vals[1] == 2.5f && vals[2] == -7.0f, "RowMajorTuple non-zero defaults mismatch");
    }
}

void test_cow_isolation_resize_and_drop_tail() {
    auto cache = std::make_shared<TieredCache>(TieredCacheConfig {
        .memory_limit_bytes = 32ULL * 1024ULL * 1024ULL,
        .cache_dir = {}
    });

    auto schema = make_splat_like_schema(1024, 9);
    TieredTable a(schema, 2500, cache);
    {
        auto hot_w = a.pin_write_partition(0, 0);
        auto x = hot_w.column<float>(0);
        for (size_t i = 0; i < x.size(); ++i) {
            x[i] = static_cast<float>(i);
        }
        auto sh_w = a.pin_write_partition(3, 0);
        sh_w.tuples<float>()[0] = 99.0f;
    }

    const uint64_t l1_before_copy = cache->stats().l1_resident_bytes;
    TieredTable b = a; // O(pages) COW copy
    require(cache->stats().l1_resident_bytes == l1_before_copy, "COW copy must allocate 0 extra L1 bytes");
    require(page0_id(a, 0) == page0_id(b, 0), "COW copy must share partition 0 page 0");
    require(page0_id(a, 3) == page0_id(b, 3), "COW copy must share partition 3 page 0");

    // Evict all unpinned pages to L2 disk first, then mutate b with partial write to test COW from Evicted state!
    cache->evict_bytes(1024ULL * 1024ULL * 1024ULL);
    require(cache->stats().l1_resident_bytes == 0, "evict_bytes must flush resident pages");
    {
        auto hot_b = b.pin_write_partition(0, 0, false);
        hot_b.column<float>(0)[10] = -1234.5f;
    }
    require(page0_id(a, 0) != page0_id(b, 0), "COW write must split page identity");
    require(page0_id(a, 3) == page0_id(b, 3), "Untouched partition must stay shared");

    {
        auto hot_a = a.pin_read_partition(0, 0);
        auto hot_b = b.pin_read_partition(0, 0);
        require(hot_a.column<float>(0)[10] == 10.0f, "COW write corrupted source table");
        require(hot_b.column<float>(0)[10] == -1234.5f, "COW write lost mutated value");
        require(hot_b.column<float>(0)[11] == 11.0f, "COW clone lost untouched neighbor value");
    }

    // Drop tail partition (ColdSH) in O(1) on b; a keeps its ColdSH and full layout intact.
    b.drop_tail_partitions(3);
    require(b.partition_count() == 3 && b.layout().partitions.size() == 3, "drop_tail_partitions did not drop partition 3");
    require(a.partition_count() == 4 && a.layout().partitions.size() == 4, "drop_tail_partitions mutated COW sibling layout");
    {
        auto sh_a = a.pin_read_partition(3, 0);
        require(sh_a.tuples<float>()[0] == 99.0f, "Dropping partition on b affected a");
    }

    // Shrink and regrow must reset newly exposed tail rows to defaults (QuatW = 1.0f, X = 0.0f).
    {
        auto shape_w = b.pin_write_partition(1, 0);
        shape_w.column<float>(6)[200] = 5.0f;
    }
    b.resize(100);
    require(b.row_count() == 100 && b.page_count() == 1, "Shrink resize mismatch");
    b.resize(300);
    {
        auto hot_r = b.pin_read_partition(0, 0);
        auto shape_r = b.pin_read_partition(1, 0);
        require(hot_r.column<float>(0)[99] == 99.0f, "Preserved prefix lost on shrink+grow");
        require(hot_r.column<float>(0)[200] == 0.0f, "Regrown tail X was not reset to default 0.0f");
        require(shape_r.column<float>(6)[200] == 1.0f, "Regrown tail QuatW was not reset to default 1.0f");
    }
}

void test_eviction_tiers_clean_drop_streaming_and_cleanup() {
    // 1) Verify default cache_dir creates self-created subfolder under temp_directory_path() and cleans up on exit!
    std::filesystem::path default_session_dir;
    {
        ScopedCacheScope scope(TieredCacheConfig {
            .memory_limit_bytes = 2ULL * 1024ULL * 1024ULL,
            .cache_dir = {}
        });
        auto cache = scope.cache();
        default_session_dir = cache->scratch().directory();

        require(
            std::filesystem::equivalent(default_session_dir.parent_path(), std::filesystem::temp_directory_path()),
            "Default ScratchStore directory must live inside OS temp directory"
        );
        require(
            default_session_dir.filename().string().starts_with("splat-transform-cache-"),
            "Session cache folder name must use splat-transform-cache- prefix"
        );

        // Verify TieredCache::current() propagates across worker threads inside ScopedCacheScope.
        std::atomic<bool> worker_saw_scope { false };
        std::thread worker([&] { worker_saw_scope.store(TieredCache::current().get() == cache.get()); });
        worker.join();
        require(worker_saw_scope.load(), "Worker thread did not observe active ScopedCacheScope");

        // Build 1-partition tables across Archive, Cold, and Hot tiers (each page = 256 KiB).
        auto make_tier_table = [&](ResidencyTier tier, size_t pages) {
            TableSchema s;
            s.preferred_page_rows = 65536; // 65536 * 4B = 256 KiB per page
            s.fields = { FieldDesc {
                .name = "v",
                .type = ElementType::Float32,
                .arity = 1,
                .tier = tier,
                .pattern = AccessPattern::ColumnarSoA,
                .partition_group = 0
            } };
            return TieredTable(s, pages * 65536, cache);
        };

        auto hot_tbl = make_tier_table(ResidencyTier::Hot, 2);         // 512 KiB
        auto cold_tbl = make_tier_table(ResidencyTier::Cold, 2);       // 512 KiB
        auto archive_tbl = make_tier_table(ResidencyTier::Archive, 2); // 512 KiB

        for (size_t p = 0; p < 2; ++p) {
            {
                auto w = hot_tbl.pin_write_partition(0, p);
                std::fill(w.column<float>(0).begin(), w.column<float>(0).end(), 100.0f + static_cast<float>(p));
            }
            {
                auto w = cold_tbl.pin_write_partition(0, p);
                std::fill(w.column<float>(0).begin(), w.column<float>(0).end(), 200.0f + static_cast<float>(p));
            }
            {
                auto w = archive_tbl.pin_write_partition(0, p);
                std::fill(w.column<float>(0).begin(), w.column<float>(0).end(), 300.0f + static_cast<float>(p));
            }
        }
        require(cache->stats().l1_resident_bytes == 6ULL * 256ULL * 1024ULL, "Expected 1.5 MiB resident before reserve");

        // Reserve 1.5 MiB of compute memory under 2 MiB limit -> must evict >= 1 MiB (Archive & Cold first, Hot stays!).
        {
            auto rsv = cache->budget().reserve_compute(1536ULL * 1024ULL);
            const auto st = cache->stats();
            require(st.page_evictions >= 4, "ScopedReservation must trigger eviction of >= 4 pages");
            require(st.l1_resident_bytes <= 512ULL * 1024ULL, "L1 resident bytes should drop to <= 512 KiB");
            require(cache->scratch().has_backing_file(), "Spilled pages must open backing file");
            require(std::filesystem::exists(default_session_dir), "Session cache subfolder must exist while spilled");

            // Hot pages should NOT have been faulted out (0 page_fault_reads when reading Hot!).
            const uint64_t faults_before_hot = cache->stats().page_fault_reads;
            for (size_t p = 0; p < 2; ++p) {
                auto r = hot_tbl.pin_read_partition(0, p);
                require(r.column<float>(0)[0] == 100.0f + static_cast<float>(p), "Hot page data mismatch");
            }
            require(
                cache->stats().page_fault_reads == faults_before_hot,
                "Archive/Cold should be evicted before Hot pages"
            );
        }

        // Read evicted Archive page (fault in as CLEAN), then evict 256 KiB (Archive first) -> 0 extra disk bytes written!
        {
            auto r = archive_tbl.pin_read_partition(0, 0);
            require(r.column<float>(0)[0] == 300.0f, "Reloaded Archive page data mismatch");
        }
        const uint64_t written_before_clean_evict = cache->stats().l2_bytes_written;
        require(cache->evict_bytes(256ULL * 1024ULL) >= 256ULL * 1024ULL, "Clean Archive eviction did not free 256 KiB");
        require(
            cache->stats().l2_bytes_written == written_before_clean_evict,
            "Evicting a clean page with existing DiskExtent must perform 0 disk writes"
        );

        // Scan-resistant Streaming test: stream 12 pages (3 MiB) with PinHint::Streaming while Hot pages sit in L1.
        auto stream_tbl = make_tier_table(ResidencyTier::Warm, 12);
        for (size_t p = 0; p < 12; ++p) {
            auto w = stream_tbl.pin_write_partition(0, p, true, PinHint::Streaming);
            std::fill(w.column<float>(0).begin(), w.column<float>(0).end(), static_cast<float>(p));
        }
        for (size_t p = 0; p < 12; ++p) {
            auto r = stream_tbl.pin_read_partition(0, p, PinHint::Streaming);
            require(r.column<float>(0)[0] == static_cast<float>(p), "Streamed page value mismatch");
            require(r.column<float>(0).back() == static_cast<float>(p), "Streamed page tail value mismatch");
        }

        hot_tbl.clear();
        cold_tbl.clear();
        archive_tbl.clear();
        stream_tbl.clear();
        require(cache->stats().l1_resident_bytes == 0, "Clearing tables must release all L1 RAM");
        require(cache->stats().l2_allocated_disk_bytes == 0, "Clearing tables must reclaim all L2 disk extents");
    }

    require(
        !std::filesystem::exists(default_session_dir),
        "Self-created temp session cache directory was not cleaned up on exit"
    );

    // 2) Verify user-provided pre-existing cacheDir keeps user files intact while removing session_dir!
    const auto user_base = std::filesystem::temp_directory_path() / "splat_transform_user_cache_test";
    ScopedDirCleanup user_base_cleanup { user_base };
    std::filesystem::create_directories(user_base);
    const auto sentinel = user_base / "keep_me.txt";
    {
        std::ofstream out(sentinel);
        out << "preserve";
    }
    std::filesystem::path user_session_dir;
    {
        ScratchStore store(user_base, true);
        user_session_dir = store.directory();
        std::vector<std::byte> compressible(131072, std::byte { 0x5A });
        const auto ext_comp = store.write_page(compressible);
        require(ext_comp.valid() && ext_comp.compressed, "Compressible 128 KiB page should use Zstd compression");
        require(ext_comp.stored_bytes * 100 <= compressible.size() * 85, "Compressed size must be <= 85% of raw");
        require(std::filesystem::exists(user_session_dir), "Session dir must exist under user cacheDir");

        // Incompressible random data must fall back cleanly to uncompressed raw storage.
        std::vector<std::byte> random_data(131072);
        std::mt19937_64 rng(0xCAFEBABEULL);
        for (size_t i = 0; i < random_data.size(); i += 8) {
            const uint64_t val = rng();
            std::memcpy(random_data.data() + i, &val, 8);
        }
        const auto ext_raw = store.write_page(random_data);
        require(ext_raw.valid() && !ext_raw.compressed, "Incompressible page must fall back to raw storage");
        require(ext_raw.stored_bytes == random_data.size(), "Raw stored_bytes mismatch");

        std::vector<std::byte> read_back(131072);
        store.read_page(ext_comp, read_back);
        require(read_back == compressible, "Compressed page roundtrip mismatch");
        store.read_page(ext_raw, read_back);
        require(read_back == random_data, "Uncompressed page roundtrip mismatch");

        // Jumbo page (> 1 MiB TLS scratch cap) write/read roundtrip.
        std::vector<std::byte> jumbo(2ULL * 1024ULL * 1024ULL, std::byte { 0x3C });
        const auto ext_jumbo = store.write_page(jumbo);
        require(ext_jumbo.valid() && ext_jumbo.compressed, "Jumbo compressible page should use Zstd compression");
        std::vector<std::byte> jumbo_back(jumbo.size());
        store.read_page(ext_jumbo, jumbo_back);
        require(jumbo_back == jumbo, "Jumbo compressed page roundtrip mismatch");
        store.free_extent(ext_jumbo);

        // Extent free & reuse test.
        const uint64_t alloc_before = store.allocated_disk_bytes();
        store.free_extent(ext_raw);
        require(store.allocated_disk_bytes() < alloc_before, "free_extent did not reclaim allocated_disk_bytes");
        const auto ext_reused = store.write_page(random_data);
        require(ext_reused.offset == ext_raw.offset, "Freed extent slot should be reused");
        store.free_extent(ext_comp);
        store.free_extent(ext_reused);
        require(store.allocated_disk_bytes() == 0, "All freed extents should bring allocated_disk_bytes to 0");
    }
    require(!std::filesystem::exists(user_session_dir), "User cacheDir session subfolder must be removed on exit");
    require(std::filesystem::exists(sentinel), "Pre-existing user file in cacheDir must never be deleted");

    // 3) Verify non-existent custom cacheDir created by ScratchStore is cleaned up when empty,
    //    even if a staged file created session_dir before ScratchStore::ensure_open() ran!
    std::error_code cleanup_ec;
    const auto fresh_base = std::filesystem::temp_directory_path() / "splat_transform_fresh_cache_test";
    ScopedDirCleanup fresh_base_cleanup { fresh_base };
    std::filesystem::remove_all(fresh_base, cleanup_ec);
    {
        ScratchStore store(fresh_base, false);
        // Simulate StagedTempFile creating base_dir/session_dir before ScratchStore spills.
        std::filesystem::create_directories(store.directory());
        std::vector<std::byte> buf(65536, std::byte { 7 });
        const auto ext = store.write_page(buf);
        require(std::filesystem::exists(store.directory()), "Fresh session dir should exist after write");
        store.free_extent(ext);
    }
    require(!std::filesystem::exists(fresh_base), "Newly-created empty custom cacheDir should be removed on exit");
}

void test_multithreaded_48mb_under_4mb_budget() {
    constexpr uint64_t BUDGET_BYTES = 4ULL * 1024ULL * 1024ULL; // Strict 4 MiB limit
    constexpr size_t PAGE_ROWS = 16384;
    constexpr size_t PAGE_COUNT = 64; // 1,048,576 rows total
    constexpr size_t TOTAL_ROWS = PAGE_ROWS * PAGE_COUNT;
    constexpr size_t THREAD_COUNT = 8;

    std::filesystem::path session_dir;
    {
        auto cache = std::make_shared<TieredCache>(TieredCacheConfig {
            .memory_limit_bytes = BUDGET_BYTES,
            .cache_dir = {}
        });
        session_dir = cache->scratch().directory();

        TableSchema schema;
        schema.preferred_page_rows = static_cast<uint32_t>(PAGE_ROWS);
        schema.fields = {
            FieldDesc { .name = "c0", .type = ElementType::Float32, .arity = 1, .tier = ResidencyTier::Hot, .pattern = AccessPattern::ColumnarSoA, .partition_group = 0 },
            FieldDesc { .name = "c1", .type = ElementType::Float32, .arity = 1, .tier = ResidencyTier::Hot, .pattern = AccessPattern::ColumnarSoA, .partition_group = 0 },
            FieldDesc { .name = "c2", .type = ElementType::Float32, .arity = 1, .tier = ResidencyTier::Hot, .pattern = AccessPattern::ColumnarSoA, .partition_group = 0 },
            FieldDesc { .name = "c3", .type = ElementType::Float32, .arity = 1, .tier = ResidencyTier::Hot, .pattern = AccessPattern::ColumnarSoA, .partition_group = 0 },
            FieldDesc { .name = "tup", .type = ElementType::Float32, .arity = 8, .tier = ResidencyTier::Cold, .pattern = AccessPattern::RowMajorTuple, .partition_group = 1 }
        };

        TieredTable table(schema, TOTAL_ROWS, cache);
        require(table.page_count() == PAGE_COUNT, "Expected 64 pages");

        std::atomic<bool> failed { false };
        std::string failure_msg;
        std::mutex error_mutex;
        auto record_error = [&](const std::string& msg) {
            std::lock_guard lock(error_mutex);
            if (!failed.exchange(true)) {
                failure_msg = msg;
            }
        };

        std::barrier phase_barrier(THREAD_COUNT);
        std::vector<std::thread> threads;
        threads.reserve(THREAD_COUNT);

        for (size_t tid = 0; tid < THREAD_COUNT; ++tid) {
            threads.emplace_back([&, tid] {
                try {
                    for (size_t p = tid; p < PAGE_COUNT; p += THREAD_COUNT) {
                        {
                            auto w0 = table.pin_write_partition(0, p, true, PinHint::Normal);
                            auto c0 = w0.column<float>(0);
                            auto c1 = w0.column<float>(1);
                            auto c2 = w0.column<float>(2);
                            auto c3 = w0.column<float>(3);
                            const float base = static_cast<float>(p * 100);
                            for (size_t r = 0; r < PAGE_ROWS; ++r) {
                                const float rf = static_cast<float>(r & 255);
                                c0[r] = base + rf;
                                c1[r] = base - rf;
                                c2[r] = static_cast<float>((p ^ r) & 1023);
                                c3[r] = static_cast<float>(p + 1);
                            }
                        }
                        {
                            auto w1 = table.pin_write_partition(1, p, true, PinHint::Streaming);
                            auto tup = w1.tuples<float>();
                            for (size_t r = 0; r < PAGE_ROWS; ++r) {
                                const size_t idx = r * 8;
                                const uint32_t seed = static_cast<uint32_t>(p * 1315423911u + r * 2654435761u);
                                for (size_t k = 0; k < 8; ++k) {
                                    tup[idx + k] = (p % 2 == 0)
                                                       ? static_cast<float>(p * 16 + k)
                                                       : static_cast<float>((seed >> (k * 3)) & 0xFFFFu);
                                }
                            }
                        }
                    }

                    phase_barrier.arrive_and_wait();

                    for (size_t iter = 0; iter < 3; ++iter) {
                        if (tid == 0 && iter == 1) {
                            auto rsv = cache->budget().reserve_compute(1024ULL * 1024ULL);
                            std::this_thread::yield();
                        }
                        for (size_t step = 0; step < PAGE_COUNT; step += THREAD_COUNT) {
                            const size_t read_p = (step + tid * 7 + iter * 13) % PAGE_COUNT;
                            auto r0 = table.pin_read_partition(0, read_p, PinHint::Streaming);
                            const auto c0 = r0.column<float>(0);
                            const auto c3 = r0.column<float>(3);
                            if (c3[0] != static_cast<float>(read_p + 1) ||
                                c0[17] != static_cast<float>(read_p * 100) + 17.0f) {
                                record_error("Phase 2 partition 0 data mismatch on page " + std::to_string(read_p));
                                return;
                            }
                        }
                    }

                    phase_barrier.arrive_and_wait();

                    for (size_t p = tid; p < PAGE_COUNT; p += THREAD_COUNT) {
                        {
                            auto r0 = table.pin_read_partition(0, p, PinHint::Streaming);
                            const auto c0 = r0.column<float>(0);
                            const auto c1 = r0.column<float>(1);
                            const auto c2 = r0.column<float>(2);
                            const auto c3 = r0.column<float>(3);
                            const float base = static_cast<float>(p * 100);
                            for (size_t r = 0; r < PAGE_ROWS; ++r) {
                                const float rf = static_cast<float>(r & 255);
                                if (c0[r] != base + rf || c1[r] != base - rf ||
                                    c2[r] != static_cast<float>((p ^ r) & 1023) ||
                                    c3[r] != static_cast<float>(p + 1)) {
                                    record_error("Phase 3 SoA verification failed at page " + std::to_string(p));
                                    return;
                                }
                            }
                        }
                        {
                            auto r1 = table.pin_read_partition(1, p, PinHint::Streaming);
                            const auto tup = r1.tuples<float>();
                            for (size_t r = 0; r < PAGE_ROWS; ++r) {
                                const size_t idx = r * 8;
                                const uint32_t seed = static_cast<uint32_t>(p * 1315423911u + r * 2654435761u);
                                for (size_t k = 0; k < 8; ++k) {
                                    const float expected = (p % 2 == 0)
                                                               ? static_cast<float>(p * 16 + k)
                                                               : static_cast<float>((seed >> (k * 3)) & 0xFFFFu);
                                    if (tup[idx + k] != expected) {
                                        record_error("Phase 3 Tuple verification failed at page " + std::to_string(p));
                                        return;
                                    }
                                }
                            }
                        }
                    }
                } catch (const std::exception& err) {
                    record_error(std::string("Worker thread threw: ") + err.what());
                }
            });
        }

        for (auto& t : threads) {
            t.join();
        }
        if (failed.load()) {
            throw std::runtime_error(failure_msg);
        }

        const auto st = cache->stats();
        require(st.page_evictions > 0, "48 MiB under 4 MiB budget must trigger evictions");
        require(st.page_fault_reads > 0, "48 MiB under 4 MiB budget must trigger L2 page fault reads");
        require(st.l2_bytes_written > 0, "48 MiB under 4 MiB budget must write bytes to L2");
        require(st.l2_bytes_read > 0, "48 MiB under 4 MiB budget must read bytes from L2");
        require(
            st.l1_resident_bytes <= BUDGET_BYTES + 2ULL * 1024ULL * 1024ULL,
            "L1 resident bytes exceeded bounded budget margin after stress test"
        );

        // TieredArray<uint64_t> paged read/write sanity test under the same tight cache.
        TieredArray<uint64_t> arr(100000, ResidencyTier::Warm, cache, 16384);
        {
            auto w0 = arr.pin_write_page(0, false);
            w0.tuples<uint64_t>()[0] = 0x1122334455667788ULL;
            auto w_last = arr.pin_write_page(arr.page_count() - 1, false);
            w_last.tuples<uint64_t>().back() = 0x8877665544332211ULL;
        }
        {
            auto r0 = arr.pin_read_page(0);
            auto r_mid = arr.pin_read_page(3);
            auto r_last = arr.pin_read_page(arr.page_count() - 1);
            require(r0.tuples<uint64_t>()[0] == 0x1122334455667788ULL, "TieredArray index 0 mismatch");
            require(r_mid.tuples<uint64_t>()[0] == 0ULL, "TieredArray unwritten default mismatch");
            require(r_last.tuples<uint64_t>().back() == 0x8877665544332211ULL, "TieredArray tail index mismatch");
        }

        table.clear();
        arr.table().clear();
        require(cache->stats().l1_resident_bytes == 0, "All L1 frames must be freed after clear");
        require(cache->stats().l2_allocated_disk_bytes == 0, "All L2 extents must be reclaimed after clear");
    }

    require(
        !std::filesystem::exists(session_dir),
        "Stress test session cache folder must be cleaned up on cache destruction"
    );
}

void test_unlimited_in_memory_mode() {
    // 1) MemoryBudget(0) semantics
    uint64_t evict_calls = 0;
    MemoryBudget budget(0, [&](uint64_t bytes) -> uint64_t {
        ++evict_calls;
        return bytes;
    });
    require(budget.is_unlimited(), "MemoryBudget(0) must report is_unlimited() == true");
    require(budget.limit_bytes() == 0, "MemoryBudget(0) limit_bytes must be 0");
    require(
        budget.headroom_bytes() == std::numeric_limits<uint64_t>::max(),
        "Unlimited MemoryBudget headroom_bytes must be uint64_t::max()"
    );
    require(
        budget.recommended_concurrency(1024ULL * 1024ULL * 1024ULL, 16) == 16,
        "Unlimited recommended_concurrency must return max_workers"
    );
    require(
        budget.recommended_concurrency(1024ULL, 0) == 1,
        "Unlimited recommended_concurrency must clamp max_workers=0 to 1"
    );

    {
        auto rsv = budget.reserve_compute(64ULL * 1024ULL * 1024ULL);
        require(static_cast<bool>(rsv), "Unlimited reserve_compute must return active reservation");
        require(budget.reserved_bytes() == 64ULL * 1024ULL * 1024ULL, "Unlimited reserve_compute must track reserved_bytes");
        require(evict_calls == 0, "Unlimited reserve_compute must never invoke evict callback");
        require(
            budget.headroom_bytes() == std::numeric_limits<uint64_t>::max(),
            "Unlimited headroom_bytes must remain uint64_t::max() while reserved"
        );
    }
    require(budget.reserved_bytes() == 0, "ScopedReservation must release reserved_bytes in unlimited mode");

    // 2) Default TieredCacheConfig{} (std::nullopt) must still use 80% available RAM (bounded, not unlimited).
    {
        auto default_cache = std::make_shared<TieredCache>(TieredCacheConfig {});
        require(!default_cache->budget().is_unlimited(), "Default TieredCacheConfig{} must not be unlimited");
        require(default_cache->budget().limit_bytes() > 0, "Default TieredCacheConfig{} must resolve positive limit");
    }

    // 3) TieredCache({ .memory_limit_bytes = 0 }) => Pure In-Memory Mode: 0 evictions, 0 L2 disk I/O, no backing file.
    auto cache = std::make_shared<TieredCache>(TieredCacheConfig {
        .memory_limit_bytes = 0,
        .cache_dir = {}
    });
    require(cache->budget().is_unlimited(), "TieredCache(0) must be unlimited");
    require(cache->budget().limit_bytes() == 0, "TieredCache(0) limit_bytes must be 0");
    require(
        cache->budget().headroom_bytes() == std::numeric_limits<uint64_t>::max(),
        "TieredCache(0) headroom_bytes must be uint64_t::max()"
    );
    require(
        cache->budget().recommended_concurrency(1024ULL * 1024ULL * 1024ULL, 12) == 12,
        "TieredCache(0) recommended_concurrency must return max_workers"
    );

    auto schema = make_splat_like_schema(16384, 9);
    TieredTable table(schema, 16384 * 4, cache);
    for (size_t p = 0; p < table.page_count(); ++p) {
        {
            auto hot = table.pin_write_partition(0, p, true, PinHint::Normal);
            std::fill(hot.column<float>(0).begin(), hot.column<float>(0).end(), static_cast<float>(p + 1));
        }
        {
            auto sh = table.pin_write_partition(3, p, true, PinHint::Streaming);
            std::fill(sh.tuples<float>().begin(), sh.tuples<float>().end(), static_cast<float>(p + 10));
        }
    }

    const uint64_t expected_l1 = static_cast<uint64_t>(table.page_count()) *
                                 (static_cast<uint64_t>(table.layout().partitions[0].page_byte_size) +
                                  static_cast<uint64_t>(table.layout().partitions[3].page_byte_size));
    require(cache->stats().l1_resident_bytes == expected_l1, "Unlimited mode must keep 100% of written pages in L1");

    table.set_tier_override(ResidencyTier::Archive);
    const uint64_t freed = cache->evict_bytes(1024ULL * 1024ULL * 1024ULL);
    require(freed == 0, "Unlimited evict_bytes must return 0");
    {
        auto big_rsv = cache->budget().reserve_compute(1024ULL * 1024ULL * 1024ULL);
        require(cache->budget().reserved_bytes() == 1024ULL * 1024ULL * 1024ULL, "Unlimited reserve_compute tracking mismatch");
        require(cache->stats().page_evictions == 0, "Unlimited reserve_compute must not evict pages");
    }

    const auto st = cache->stats();
    require(st.memory_limit_bytes == 0, "Unlimited stats.memory_limit_bytes must be 0");
    require(st.l1_resident_bytes == expected_l1, "Unlimited mode must retain 100% of pages in L1 after eviction calls");
    require(st.page_evictions == 0, "Unlimited mode must perform 0 page evictions");
    require(st.page_fault_reads == 0, "Unlimited mode must perform 0 page fault reads");
    require(st.l2_allocated_disk_bytes == 0, "Unlimited mode must allocate 0 L2 disk bytes");
    require(st.l2_bytes_written == 0, "Unlimited mode must write 0 L2 disk bytes");
    require(st.l2_bytes_read == 0, "Unlimited mode must read 0 L2 disk bytes");
    require(!cache->scratch().has_backing_file(), "Unlimited mode must never open ScratchStore backing file");
    require(
        !std::filesystem::exists(cache->scratch().directory()),
        "Unlimited mode must never create temp cache directory on disk"
    );

    for (size_t p = 0; p < table.page_count(); ++p) {
        auto hot = table.pin_read_partition(0, p);
        auto sh = table.pin_read_partition(3, p);
        require(hot.column<float>(0).front() == static_cast<float>(p + 1), "Unlimited mode hot data mismatch");
        require(sh.tuples<float>().back() == static_cast<float>(p + 10), "Unlimited mode SH data mismatch");
    }
    require(cache->stats().page_fault_reads == 0, "Reading in unlimited mode must incur 0 page faults");

    table.clear();
    require(cache->stats().l1_resident_bytes == 0, "Clearing table in unlimited mode must free all L1 RAM");
}

void test_compact_tail_pages_and_shared_non_zero_prototypes() {
    auto cache = std::make_shared<TieredCache>(TieredCacheConfig {
        .memory_limit_bytes = 64ULL * 1024ULL * 1024ULL,
        .cache_dir = {}
    });

    auto schema = make_splat_like_schema(65536, 45);

    // 1) Compact power-of-two capacity_rows for small tables (< 65,536 rows) and shared non-zero prototypes.
    TieredTable small_a(schema, 4000, cache);
    TieredTable small_b(schema, 3500, cache);
    require(small_a.page_count() == 1 && small_b.page_count() == 1, "Small tables must have 1 logical page");
    require(small_a.page_capacity_rows(0, 0) == 4096, "4000 rows must round capacity_rows to 4096");
    require(small_a.page_capacity_rows(1, 0) == 4096, "WarmShape capacity_rows must be 4096");
    require(small_a.page_capacity_rows(3, 0) == 4096, "ColdSH capacity_rows must be 4096");
    require(small_b.page_capacity_rows(1, 0) == 4096, "3500 rows must round capacity_rows to 4096");

    // Non-zero WarmShape prototype frames with identical capacity_rows must be shared across tables!
    TieredTable tiny(schema, 12, cache);
    require(tiny.page_capacity_rows(1, 0) == 64, "12 rows must clamp capacity_rows to minimum 64");
    {
        auto la = small_a.pin_read_partition(1, 0);
        auto lb = small_b.pin_read_partition(1, 0);
        auto lt = tiny.pin_read_partition(1, 0);
        require(la.rows() == 4000 && small_a.page_capacity_rows(1, 0) == 4096, "Compact read lease metadata mismatch");
        const auto qw_a = la.column<float>(6);
        const auto qw_b = lb.column<float>(6);
        const auto qw_t = lt.column<float>(6);
        require(qw_a.data() != nullptr && qw_a.data() == qw_b.data(), "Non-zero WarmShape prototypes must be shared across tables");
        require(qw_t.data() != nullptr && qw_t.data() != qw_a.data(), "Different capacity_rows must use distinct prototypes");
        require(qw_a.size() == 4000 && qw_a.front() == 1.0f && qw_a.back() == 1.0f, "Compact QuatW default mismatch");
    }
    require(cache->stats().l1_resident_bytes == 0, "Reading compact prototype must consume 0 L1 RAM");

    // Writing all 4 partitions on a 4,000-row table must consume ~1/16th of a full 65,536-row page.
    {
        auto hot_w = small_a.pin_write_partition(0, 0, true);
        hot_w.column<float>(0)[0] = 1.25f;
        hot_w.column<float>(0)[3999] = 9.75f;
        auto shape_w = small_a.pin_write_partition(1, 0, false);
        shape_w.column<float>(0)[10] = 2.5f;
        auto color_w = small_a.pin_write_partition(2, 0, true);
        color_w.column<float>(1)[3999] = 0.5f;
        auto sh_w = small_a.pin_write_partition(3, 0, true);
        sh_w.tuples<float>()[3999 * 45 + 44] = -3.25f;
    }
    const uint64_t expected_compact_bytes =
        small_a.layout().partitions[0].frame_byte_size(4096) +
        small_a.layout().partitions[1].frame_byte_size(4096) +
        small_a.layout().partitions[2].frame_byte_size(4096) +
        small_a.layout().partitions[3].frame_byte_size(4096);
    const uint64_t full_page_bytes =
        small_a.layout().partitions[0].page_byte_size +
        small_a.layout().partitions[1].page_byte_size +
        small_a.layout().partitions[2].page_byte_size +
        small_a.layout().partitions[3].page_byte_size;
    require(cache->stats().l1_resident_bytes == expected_compact_bytes, "Compact L1 resident bytes mismatch");
    require(expected_compact_bytes * 10 < full_page_bytes, "Compact 4000-row table must use <10% of full 65536-row frame");

    // 2) Growing a partial tail page past capacity_rows (4000 -> 10000 -> 66036) across Resident, COW, and Evicted states!
    TieredTable cow_copy = small_a;
    cache->evict_bytes(1024ULL * 1024ULL * 1024ULL);
    small_a.resize(10000);
    require(small_a.page_count() == 1 && small_a.page_capacity_rows(1, 0) == 16384, "Grown tail page cap must be 16384");
    {
        auto hot_r = small_a.pin_read_partition(0, 0);
        auto shape_r = small_a.pin_read_partition(1, 0);
        auto color_r = small_a.pin_read_partition(2, 0);
        auto sh_r = small_a.pin_read_partition(3, 0);
        require(hot_r.column<float>(0)[0] == 1.25f && hot_r.column<float>(0)[3999] == 9.75f, "Preserved Hot prefix mismatch");
        require(hot_r.column<float>(0)[4000] == 0.0f && hot_r.column<float>(0)[9999] == 0.0f, "Grown Hot tail must default to 0");
        require(shape_r.column<float>(0)[10] == 2.5f && shape_r.column<float>(6)[10] == 1.0f, "Preserved Shape prefix mismatch");
        require(shape_r.column<float>(6)[4000] == 1.0f && shape_r.column<float>(6)[9999] == 1.0f, "Grown QuatW tail must default to 1.0f");
        require(color_r.column<float>(1)[3999] == 0.5f && color_r.column<float>(1)[4000] == 0.0f, "Grown Color tail mismatch");
        require(sh_r.tuples<float>()[3999 * 45 + 44] == -3.25f && sh_r.tuples<float>()[4000 * 45] == 0.0f, "Grown SH tail mismatch");
    }
    require(cow_copy.row_count() == 4000 && cow_copy.page_capacity_rows(1, 0) == 4096, "COW copy must remain unaffected by resize");
    require(cow_copy.pin_read_partition(0, 0).column<float>(0)[3999] == 9.75f, "COW copy data corrupted");

    small_a.resize(66036);
    require(small_a.page_count() == 2, "Expected 2 pages after growing to 66036 rows");
    require(small_a.page_capacity_rows(1, 0) == 65536, "Full page 0 must expand to cap=65536");
    require(small_a.page_capacity_rows(1, 1) == 512, "Partial tail page 1 (500 rows) must allocate compact cap=512");
    {
        auto shape0 = small_a.pin_read_partition(1, 0);
        auto shape1 = small_a.pin_read_partition(1, 1);
        require(shape0.column<float>(0)[10] == 2.5f && shape0.column<float>(6)[65535] == 1.0f, "Expanded page 0 mismatch");
        require(shape1.rows() == 500 && shape1.column<float>(6)[499] == 1.0f, "New compact tail page 1 mismatch");
    }

    // Prototype-only tail growth must remain 0 L1 RAM.
    TieredTable proto_grow(schema, 100, cache);
    const uint64_t l1_before_proto_grow = cache->stats().l1_resident_bytes;
    proto_grow.resize(5000);
    require(proto_grow.page_capacity_rows(1, 0) == 8192, "Prototype-only resize must update capacity_rows to 8192");
    require(cache->stats().l1_resident_bytes == l1_before_proto_grow, "Prototype-only resize must allocate 0 L1 RAM");
    require(proto_grow.pin_read_partition(1, 0).column<float>(6)[4999] == 1.0f, "Prototype-only grown QuatW default mismatch");
}

void test_audit_regressions() {
    auto cache = std::make_shared<TieredCache>(TieredCacheConfig {
        .memory_limit_bytes = 4ULL * 1024ULL * 1024ULL,
        .cache_dir = {}
    });

    // 1) Frame alignment tail zeroing on overwrite_full_page = true.
    {
        auto sh1_schema = make_splat_like_schema(65536, 9); // 9 floats = 36 B/row
        TieredTable tbl(sh1_schema, 128, cache);            // cap = 128 -> raw = 4608, frame = 8192 (3584 B tail)
        auto w = tbl.pin_write_partition(3, 0, true, PinHint::Streaming);
        std::fill(w.tuples<float>().begin(), w.tuples<float>().end(), 1.5f);
        const size_t raw_used = 128u * 36u;
        const size_t frame_bytes = tbl.layout().partitions[3].frame_byte_size(128);
        require(frame_bytes > raw_used, "Expected non-empty 4 KiB alignment tail on 128-row SH1 page");
        const auto* raw = reinterpret_cast<const std::byte*>(w.tuples<float>().data());
        for (size_t i = raw_used; i < frame_bytes; ++i) {
            require(raw[i] == std::byte { 0 }, "Alignment tail bytes must be zeroed on overwrite_full_page");
        }
    }

    // 2) set_shared_page_block rejects mismatched partition byte size.
    {
        auto schema_a = make_splat_like_schema(1024, 9);
        auto schema_b = make_splat_like_schema(1024, 24);
        TieredTable a(schema_a, 1024, cache);
        TieredTable b(schema_b, 1024, cache);
        bool threw = false;
        try {
            b.set_shared_page_block(3, 0, a.share_page_block(3, 0));
        } catch (const std::invalid_argument&) {
            threw = true;
        }
        require(threw, "set_shared_page_block must reject blocks with mismatched page_byte_size");
    }

    // 3) Overlapping read + write / re-pin on a sole-owner table must NOT trigger false COW or lose writes!
    {
        auto schema = make_splat_like_schema(1024, 0);
        TieredTable sole(schema, 512, cache);
        {
            auto w0 = sole.pin_write_partition(0, 0, false);
            w0.column<float>(0)[0] = 11.0f;
            w0.column<float>(0)[1] = 22.0f;
        }
        const void* const orig_block = page0_id(sole, 0);

        // Hold an active read lease (bumping shared_ptr::use_count to >= 2 while table_refs == 1) AND an extra block ref.
        auto held_ref = sole.share_page_block(0, 0);
        auto read_lease = sole.pin_read_partition(0, 0);
        {
            auto write_lease = sole.pin_write_partition(0, 0, false);
            require(
                page0_id(sole, 0) == orig_block,
                "Overlapping read + write lease on sole-owner table triggered false COW split"
            );
            write_lease.column<float>(0)[1] = 99.5f;
        }
        require(read_lease.column<float>(0)[1] == 99.5f, "In-place write not visible through overlapping lease");
        read_lease.reset();

        // Also verify re-pinning write while an earlier write lease is open keeps the exact same page identity.
        {
            auto w1 = sole.pin_write_partition(0, 0, false);
            auto w2 = sole.pin_write_partition(0, 0, false);
            require(page0_id(sole, 0) == orig_block, "Overlapping write leases triggered false COW split");
            w1.column<float>(0)[2] = 33.0f;
            w2.column<float>(0)[3] = 44.0f;
        }
        held_ref.reset();

        auto verify = sole.pin_read_partition(0, 0);
        require(
            verify.column<float>(0)[0] == 11.0f && verify.column<float>(0)[1] == 99.5f &&
                verify.column<float>(0)[2] == 33.0f && verify.column<float>(0)[3] == 44.0f,
            "Overlapping lease writes on sole-owner table were lost"
        );
    }

    // 4) COW under concurrent eviction must preserve both source and mutated clone data without corruption.
    {
        auto tight_cache = std::make_shared<TieredCache>(TieredCacheConfig {
            .memory_limit_bytes = 512ULL * 1024ULL,
            .cache_dir = {}
        });
        TableSchema s;
        s.preferred_page_rows = 16384; // 64 KiB/page
        s.fields = { FieldDesc {
            .name = "v",
            .type = ElementType::Float32,
            .arity = 1,
            .tier = ResidencyTier::Warm,
            .pattern = AccessPattern::ColumnarSoA,
            .partition_group = 0
        } };
        constexpr size_t PAGES = 24;
        TieredTable src(s, PAGES * 16384, tight_cache);
        for (size_t p = 0; p < PAGES; ++p) {
            auto w = src.pin_write_partition(0, p, true);
            std::fill(w.column<float>(0).begin(), w.column<float>(0).end(), static_cast<float>(p + 1));
        }

        TieredTable dst = src;
        std::atomic<bool> stop_evicting { false };
        std::atomic<bool> worker_failed { false };
        std::thread evictor([&] {
            try {
                while (!stop_evicting.load(std::memory_order_relaxed)) {
                    tight_cache->evict_bytes(256ULL * 1024ULL);
                    std::this_thread::yield();
                }
            } catch (...) {
                worker_failed.store(true);
            }
        });
        std::thread reader([&] {
            try {
                for (int iter = 0; iter < 4; ++iter) {
                    for (size_t p = 0; p < PAGES; ++p) {
                        auto r = src.pin_read_partition(0, p);
                        if (r.column<float>(0).front() != static_cast<float>(p + 1) ||
                            r.column<float>(0).back() != static_cast<float>(p + 1)) {
                            worker_failed.store(true);
                            return;
                        }
                    }
                }
            } catch (...) {
                worker_failed.store(true);
            }
        });

        for (size_t p = 0; p < PAGES; ++p) {
            auto w = dst.pin_write_partition(0, p, false);
            w.column<float>(0)[0] = -static_cast<float>(p + 100);
            w.column<float>(0).back() = -static_cast<float>(p + 200);
        }

        reader.join();
        stop_evicting.store(true, std::memory_order_relaxed);
        evictor.join();
        require(!worker_failed.load(), "Concurrent eviction + COW reader/writer failed");

        for (size_t p = 0; p < PAGES; ++p) {
            auto rs = src.pin_read_partition(0, p);
            auto rd = dst.pin_read_partition(0, p);
            require(
                rs.column<float>(0)[0] == static_cast<float>(p + 1) &&
                    rs.column<float>(0).back() == static_cast<float>(p + 1),
                "COW source table corrupted under concurrent eviction"
            );
            require(
                rd.column<float>(0)[0] == -static_cast<float>(p + 100) &&
                    rd.column<float>(0)[1] == static_cast<float>(p + 1) &&
                    rd.column<float>(0).back() == -static_cast<float>(p + 200),
                "COW destination table lost or corrupted data under concurrent eviction"
            );
        }
    }

    // 5) set_tier_override(Archive) must NOT demote pages still shared with another live Hot COW table.
    {
        auto c = std::make_shared<TieredCache>(TieredCacheConfig {
            .memory_limit_bytes = 8ULL * 1024ULL * 1024ULL,
            .cache_dir = {}
        });
        TableSchema hot_schema;
        hot_schema.preferred_page_rows = 4096; // 16 KiB/page
        hot_schema.fields = { FieldDesc {
            .name = "v",
            .type = ElementType::Float32,
            .arity = 1,
            .tier = ResidencyTier::Hot,
            .pattern = AccessPattern::ColumnarSoA,
            .partition_group = 0
        } };
        TableSchema arch_schema = hot_schema;
        arch_schema.fields[0].tier = ResidencyTier::Archive;

        TieredTable hot_a(hot_schema, 4096 * 2, c);
        TieredTable arch(arch_schema, 4096 * 2, c);
        for (size_t p = 0; p < 2; ++p) {
            hot_a.pin_write_partition(0, p, true).column<float>(0)[0] = 10.0f + static_cast<float>(p);
            arch.pin_write_partition(0, p, true).column<float>(0)[0] = 20.0f + static_cast<float>(p);
        }
        TieredTable hot_b = hot_a; // Shared COW pages!
        hot_a.set_tier_override(ResidencyTier::Archive);

        // Evicting 32 KiB must evict the 2 Archive-only pages and leave the COW-shared Hot pages in L1.
        require(c->evict_bytes(32ULL * 1024ULL) >= 32ULL * 1024ULL, "Expected 32 KiB eviction");
        const uint64_t faults_before = c->stats().page_fault_reads;
        for (size_t p = 0; p < 2; ++p) {
            require(
                hot_b.pin_read_partition(0, p).column<float>(0)[0] == 10.0f + static_cast<float>(p),
                "Shared Hot table data mismatch"
            );
        }
        require(
            c->stats().page_fault_reads == faults_before,
            "Demoting one COW table to Archive wrongly demoted pages shared with a live Hot table"
        );
    }

    // 6) Out-of-order ScopedCacheScope destruction must unlink cleanly without leaking or resurrecting an exited scope.
    {
        auto cache_a = std::make_shared<TieredCache>(TieredCacheConfig { .memory_limit_bytes = 0, .cache_dir = {} });
        auto cache_b = std::make_shared<TieredCache>(TieredCacheConfig { .memory_limit_bytes = 0, .cache_dir = {} });
        std::weak_ptr<TieredCache> weak_a = cache_a;
        std::weak_ptr<TieredCache> weak_b = cache_b;
        const TieredCache* raw_a = cache_a.get();
        const TieredCache* raw_b = cache_b.get();

        auto scope_a = std::make_unique<ScopedCacheScope>(std::move(cache_a));
        require(TieredCache::current().get() == raw_a, "Scope A must be active");
        auto scope_b = std::make_unique<ScopedCacheScope>(std::move(cache_b));
        require(TieredCache::current().get() == raw_b, "Scope B must be active");

        // Destroy Scope A BEFORE Scope B (out of order).
        scope_a.reset();
        require(weak_a.expired(), "Out-of-order Scope A destruction leaked cache A");
        require(TieredCache::current().get() == raw_b, "Scope B must stay active after Scope A exits");

        // Destroy Scope B -> must NOT resurrect exited cache A!
        scope_b.reset();
        require(weak_b.expired(), "Scope B destruction leaked cache B");
        require(TieredCache::current().get() != raw_a && TieredCache::current().get() != raw_b, "Exited cache resurrected");
    }

    // 7) Multi-batch Clock eviction (> EVICT_BATCH_LIMIT = 4 per shard) must exhaust Archive before touching Hot,
    //    and TieredCache::evict_if_over_budget() / evict_current_if_over_budget() must enforce budget.
    {
        ScopedCacheScope scope(TieredCacheConfig {
            .memory_limit_bytes = 8ULL * 1024ULL * 1024ULL,
            .cache_dir = {}
        });
        auto c = scope.cache();
        auto make_tbl = [&](ResidencyTier tier, size_t pages) {
            TableSchema s;
            s.preferred_page_rows = 4096; // 16 KiB/page
            s.fields = { FieldDesc {
                .name = "v",
                .type = ElementType::Float32,
                .arity = 1,
                .tier = tier,
                .pattern = AccessPattern::ColumnarSoA,
                .partition_group = 0
            } };
            return TieredTable(s, pages * 4096, c);
        };
        auto hot = make_tbl(ResidencyTier::Hot, 4);           // 64 KiB
        auto archive = make_tbl(ResidencyTier::Archive, 320); // 5 MiB (5 pages per shard > EVICT_BATCH_LIMIT=4)
        for (size_t p = 0; p < 4; ++p) {
            auto w = hot.pin_write_partition(0, p, true, PinHint::Normal);
            w.column<float>(0)[0] = 10.0f + static_cast<float>(p);
        }
        for (size_t p = 0; p < 320; ++p) {
            auto w = archive.pin_write_partition(0, p, true, PinHint::Normal);
            w.column<float>(0)[0] = 50.0f + static_cast<float>(p);
        }
        const uint64_t freed = c->evict_bytes(300ULL * 16ULL * 1024ULL);
        require(freed >= 300ULL * 16ULL * 1024ULL, "Multi-batch eviction did not free requested Archive bytes");
        const uint64_t faults_before_hot = c->stats().page_fault_reads;
        for (size_t p = 0; p < 4; ++p) {
            auto r = hot.pin_read_partition(0, p);
            require(r.column<float>(0)[0] == 10.0f + static_cast<float>(p), "Hot page data mismatch");
        }
        require(
            c->stats().page_fault_reads == faults_before_hot,
            "Multi-batch Clock eviction prematurely escalated from Archive into Hot"
        );
        TieredCache::evict_current_if_over_budget();
    }
}

void test_scratch_cleanup_failure_warning() {
    struct ScopedCerrCapture {
        std::ostringstream buffer;
        std::streambuf* previous;
        ScopedCerrCapture() : previous(std::cerr.rdbuf(this->buffer.rdbuf())) {}
        ~ScopedCerrCapture() { std::cerr.rdbuf(this->previous); }
        std::string str() const { return this->buffer.str(); }
    };

    // 1) Locked file inside session_dir causes ~ScratchStore() to warn without throwing; RAII cleanup leaves 0 files.
    std::filesystem::path session_dir;
    {
        ScopedDirCleanup dir_cleanup;
#if defined(_WIN32)
        struct ScopedHandle {
            HANDLE handle = INVALID_HANDLE_VALUE;
            ~ScopedHandle() noexcept {
                if (this->handle != INVALID_HANDLE_VALUE) {
                    CloseHandle(this->handle);
                }
            }
        } lock_handle;
#else
        struct ScopedPermRestore {
            std::filesystem::path dir;
            ~ScopedPermRestore() noexcept {
                if (!this->dir.empty()) {
                    std::error_code ec;
                    std::filesystem::permissions(
                        this->dir, std::filesystem::perms::owner_all, std::filesystem::perm_options::add, ec
                    );
                }
            }
        } perm_restore;
#endif
        std::string captured;
        {
            ScopedCerrCapture cerr_capture;
            auto store = std::make_unique<ScratchStore>(std::filesystem::path {}, false);
            session_dir = store->directory();
            dir_cleanup.path = session_dir;

            std::vector<std::byte> page(4096, std::byte { 0x42 });
            (void)store->write_page(page);
            require(std::filesystem::exists(session_dir), "Session dir must exist after write_page");

            const auto lock_path = session_dir / "locked.tmp";
#if defined(_WIN32)
            lock_handle.handle = CreateFileW(
                lock_path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                nullptr
            );
            require(lock_handle.handle != INVALID_HANDLE_VALUE, "Failed to open lock file handle for test");
#else
            {
                std::ofstream out(lock_path, std::ios::binary);
                out << "locked";
            }
            std::error_code perm_ec;
            std::filesystem::permissions(
                session_dir, std::filesystem::perms::owner_write, std::filesystem::perm_options::remove, perm_ec
            );
            require(!perm_ec, "Failed to make session_dir read-only for cleanup failure test");
            perm_restore.dir = session_dir;
#endif
            store.reset();
            captured = cerr_capture.str();
        }
#if defined(_WIN32)
        require(
            captured.find("Failed to remove temporary cache directory") != std::string::npos,
            "~ScratchStore() must warn to stderr when session_dir removal fails"
        );
        require(
            captured.find(session_dir.string()) != std::string::npos,
            "Cleanup warning must include the unremoved session directory path"
        );
#else
        if (::geteuid() != 0) {
            require(
                captured.find("Failed to remove temporary cache directory") != std::string::npos,
                "~ScratchStore() must warn to stderr when session_dir removal fails"
            );
            require(
                captured.find(session_dir.string()) != std::string::npos,
                "Cleanup warning must include the unremoved session directory path"
            );
        }
#endif
    }
    require(!std::filesystem::exists(session_dir), "RAII cleanup guard must leave 0 temp files behind");

    // 2) Newly-created custom base_dir left non-empty (shared with another run or user files) must NOT warn.
    const auto shared_base = std::filesystem::temp_directory_path() / "splat_transform_shared_base_warn_test";
    ScopedDirCleanup shared_cleanup { shared_base };
    {
        std::error_code ec;
        std::filesystem::remove_all(shared_base, ec);
        std::string captured;
        std::filesystem::path shared_session;
        {
            ScopedCerrCapture cerr_capture;
            {
                ScratchStore store(shared_base, false);
                shared_session = store.directory();
                std::vector<std::byte> page(4096, std::byte { 0x11 });
                (void)store.write_page(page);
                std::ofstream sibling(shared_base / "sibling.txt");
                sibling << "keep";
            }
            captured = cerr_capture.str();
        }
        require(!std::filesystem::exists(shared_session), "Session dir must be removed cleanly");
        require(std::filesystem::exists(shared_base / "sibling.txt"), "Sibling file in base_dir must remain");
        require(
            captured.find("Failed to remove temporary cache directory") == std::string::npos,
            "Leaving a non-empty shared base_dir in place must not emit a warning"
        );
    }
}

} // namespace

int main() {
    try {
        test_memory_budget_and_spec_parsing();
        test_unlimited_in_memory_mode();
        test_layout_planner();
        test_lazy_prototype_and_non_zero_defaults();
        test_compact_tail_pages_and_shared_non_zero_prototypes();
        test_audit_regressions();
        test_scratch_cleanup_failure_warning();
        test_cow_isolation_resize_and_drop_tail();
        test_eviction_tiers_clean_drop_streaming_and_cleanup();
        test_multithreaded_48mb_under_4mb_budget();
        std::cout << "All storage engine tests passed (budget, unlimited in-memory, layout, prototype defaults, COW, 4-tier eviction, Zstd/raw L2, cleanup, 8-thread 48MiB@4MiB stress)\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "Storage test failed: " << error.what() << '\n';
        return 1;
    }
}
