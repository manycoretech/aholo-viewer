#include "splat_lod_gpu.h"
#include <gpu/compute.h>
#include <shaders/lod_edge_cost.h>
#include <shaders/lod_emit_next.h>
#include <shaders/lod_knn_query.h>
#include <shaders/lod_lbvh_build.h>
#include <shaders/lod_match.h>
#include <shaders/lod_merge_geom.h>
#include <shaders/lod_morton.h>
#include <shaders/radix_hist.h>
#include <shaders/radix_scatter.h>
#include <shaders/scan_add.h>
#include <shaders/scan_block.h>
#include <utility/logger.h>
#include <utility/parallel.h>
#include <utility/thread_pool.h>
#include <storage/memory_budget.h>
#include <algorithm>
#include <array>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstring>
#include <exception>
#include <limits>
#include <numbers>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace splat_transform::splat {
namespace {
using enum gpu::BufferAccess;
using enum gpu::BufferMemory;

constexpr float OPACITY_PRUNE_THRESHOLD = 0.005f;
constexpr size_t MAX_REDUCE_STEPS = 20;
constexpr uint32_t SCAN_TILE_ITEMS = 1024;
constexpr uint32_t RADIX_TILE_ITEMS = 1024;
constexpr uint64_t MAX_SINGLE_BUFFER_BYTES = 2ULL * 1024ULL * 1024ULL * 1024ULL;

constexpr uint64_t pct85(uint64_t bytes) noexcept {
    return (bytes / 20ULL) * 17ULL + ((bytes % 20ULL) * 17ULL) / 20ULL;
}

constexpr uint64_t align_up_u64(uint64_t value, uint64_t alignment) noexcept {
    return alignment > 1 ? ((value + alignment - 1ULL) / alignment) * alignment : value;
}

std::array<float, 3> make_gaussian_sample0_f32() noexcept {
    uint32_t seed = 0;
    auto rand = [&seed]() -> double {
        auto t = (seed += 0x6d2b79f5u);
        t = (t ^ (t >> 15)) * (t | 1u);
        t ^= t + (t ^ (t >> 7)) * (t | 61u);
        return static_cast<double>((t ^ (t >> 14)) >> 0) / 4294967296.0;
    };
    const double u1 = std::max(rand(), 1e-12);
    const double u2 = rand();
    const double u3 = std::max(rand(), 1e-12);
    const double u4 = rand();
    const double r1 = std::sqrt(-2.0 * std::log(u1));
    const double t1 = 2.0 * std::numbers::pi_v<double> * u2;
    const double r2 = std::sqrt(-2.0 * std::log(u3));
    const double t2 = 2.0 * std::numbers::pi_v<double> * u4;
    return {
        static_cast<float>(r1 * std::cos(t1)),
        static_cast<float>(r1 * std::sin(t1)),
        static_cast<float>(r2 * std::cos(t2)),
    };
}

size_t compute_stream_workers(const Splat& splat) noexcept {
    const size_t pages = splat.page_count();
    if (pages <= 1) {
        return 1;
    }
    auto& pool = utility::threading::default_pool();
    const size_t pool_threads = pool.thread_count();
    if (pool_threads <= 1) {
        return 1;
    }
    const size_t max_w = std::min(pages, pool_threads);
    const auto cache = splat.table().cache() ? splat.table().cache() : storage::TieredCache::current();
    if (cache && !cache->budget().is_unlimited()) {
        uint64_t all_page_bytes = 0;
        for (const auto& p : splat.table().layout().partitions) {
            all_page_bytes += static_cast<uint64_t>(p.page_byte_size);
        }
        return cache->budget().recommended_concurrency(
            std::max<uint64_t>(1, all_page_bytes), static_cast<uint32_t>(max_w)
        );
    }
    return max_w;
}

size_t compute_batch_pages(
    size_t cap,
    uint32_t sh_rest_count,
    const std::shared_ptr<storage::TieredCache>& cache
) noexcept {
    const size_t max_pages_for_cap = std::max<size_t>(1, (cap + Splat::PAGE_ROWS - 1) / Splat::PAGE_ROWS);
    const size_t pool_threads = std::max<size_t>(1, utility::threading::default_pool().thread_count());
    size_t max_batch = std::min({ size_t { 16 }, max_pages_for_cap, pool_threads });
    if (cache && !cache->budget().is_unlimited()) {
        const uint64_t row_staging_bytes = 60ULL + 4ULL * static_cast<uint64_t>(sh_rest_count);
        const uint64_t page_staging_bytes = static_cast<uint64_t>(Splat::PAGE_ROWS) * row_staging_bytes;
        const uint64_t max_staging_budget = cache->budget().limit_bytes() / 16ULL;
        const uint64_t two_page_bytes = 2ULL * page_staging_bytes;
        const size_t budget_pages =
            two_page_bytes > 0 ? static_cast<size_t>(max_staging_budget / two_page_bytes) : 1;
        max_batch = std::min(max_batch, std::max<size_t>(1, budget_pages));
    }
    return std::max<size_t>(1, max_batch);
}

struct ScanBlockPush {
    uint32_t count;
    uint32_t groups_x;
    uint32_t write_sums;
    uint32_t write_total;
};
static_assert(sizeof(ScanBlockPush) == 16);

struct ScanAddPush {
    uint32_t count;
    uint32_t num_tiles;
    uint32_t groups_x;
    uint32_t write_total;
};
static_assert(sizeof(ScanAddPush) == 16);

struct RadixPush {
    uint32_t count;
    uint32_t num_tiles;
    uint32_t shift;
    uint32_t groups_x;
};
static_assert(sizeof(RadixPush) == 16);

struct MortonPush {
    uint32_t count;
    uint32_t mode;
    uint32_t groups_x;
    uint32_t pad;
};
static_assert(sizeof(MortonPush) == 16);

struct LbvhBuildPush {
    uint32_t count;
    uint32_t num_leaves;
    uint32_t mode;
    uint32_t groups_x;
};
static_assert(sizeof(LbvhBuildPush) == 16);

struct KnnQueryPush {
    uint32_t count;
    uint32_t num_leaves;
    uint32_t k_eff;
    uint32_t slice_offset;
    uint32_t slice_count;
    uint32_t groups_x;
};
static_assert(sizeof(KnnQueryPush) == 24);

struct EdgeCostPush {
    uint32_t count;
    uint32_t sh_rest_count;
    uint32_t slice_offset;
    uint32_t slice_count;
    uint32_t groups_x;
    float sample0_x;
    float sample0_y;
    float sample0_z;
};
static_assert(sizeof(EdgeCostPush) == 32);

struct MatchPush {
    uint32_t count;
    uint32_t max_pairs;
    uint32_t total_pairs;
    uint32_t mode;
    uint32_t groups_x;
};
static_assert(sizeof(MatchPush) == 20);

struct MergeGeomPush {
    uint32_t pair_count;
    uint32_t slice_offset;
    uint32_t slice_count;
    uint32_t groups_x;
    float scale_boost;
};
static_assert(sizeof(MergeGeomPush) == 20);

struct EmitNextPush {
    uint32_t count;
    uint32_t pair_count;
    uint32_t sh_rest_count;
    uint32_t slice_offset;
    uint32_t slice_count;
    uint32_t mode;
    uint32_t groups_x;
};
static_assert(sizeof(EmitNextPush) == 28);

struct DispatchGrid {
    std::array<uint32_t, 3> groups;
    uint32_t groups_x;
};

// Latency-feedback submission pacer targeting ~48 ms per GPU submission for TDR immunity.
class DispatchPacer {
public:
    static constexpr uint32_t ALIGN_ROWS = 256;
    static constexpr uint32_t MIN_SLICE_ROWS = 4096;
    static constexpr uint32_t MAX_SLICE_ROWS = 2097152;
    static constexpr double TARGET_MS = 48.0;

    explicit DispatchPacer(bool uma) noexcept : slice_rows_(uma ? 65536u : 524288u) {}

    uint32_t slice_rows() const noexcept { return this->slice_rows_; }

    void observe(
        uint32_t submitted_units,
        std::chrono::steady_clock::duration gpu_latency,
        std::chrono::steady_clock::duration host_blocked
    ) noexcept {
        if (submitted_units < MIN_SLICE_ROWS) {
            return;
        }
        const double latency_ms = std::max(0.05, std::chrono::duration<double, std::milli>(gpu_latency).count());
        const double blocked_ms = std::chrono::duration<double, std::milli>(host_blocked).count();

        if (blocked_ms >= 200.0) {
            const double rate = static_cast<double>(submitted_units) / std::max(latency_ms, blocked_ms);
            this->units_per_ms_ = this->units_per_ms_ > 0.0 ? std::min(this->units_per_ms_, rate) : rate;
            const uint64_t scaled = static_cast<uint64_t>(this->units_per_ms_ * TARGET_MS);
            const uint64_t cap = std::max<uint64_t>(MIN_SLICE_ROWS, this->slice_rows_ / 2);
            this->slice_rows_ = static_cast<uint32_t>(
                std::clamp<uint64_t>(scaled, MIN_SLICE_ROWS, cap) / ALIGN_ROWS * ALIGN_ROWS
            );
            return;
        }

        if (blocked_ms <= 0.05 && latency_ms >= 36.0) {
            return;
        }

        if (blocked_ms > 0.05 && submitted_units >= std::min<uint32_t>(this->slice_rows_ / 2, 32768u)) {
            const double rate = static_cast<double>(submitted_units) / latency_ms;
            this->units_per_ms_ =
                this->units_per_ms_ > 0.0 ? (0.75 * this->units_per_ms_ + 0.25 * rate) : rate;
        } else if (!(this->units_per_ms_ > 0.0) && submitted_units >= this->slice_rows_ / 2 && latency_ms < 36.0) {
            this->units_per_ms_ = static_cast<double>(submitted_units) / latency_ms;
        }

        if (this->units_per_ms_ > 0.0) {
            const double desired = this->units_per_ms_ * TARGET_MS;
            const double max_step = latency_ms < 36.0 ? static_cast<double>(this->slice_rows_) * 2.0
                                                      : static_cast<double>(this->slice_rows_);
            const double hi = std::min<double>(MAX_SLICE_ROWS, std::max<double>(MIN_SLICE_ROWS, max_step));
            const uint64_t clamped = static_cast<uint64_t>(std::clamp<double>(desired, MIN_SLICE_ROWS, hi));
            this->slice_rows_ = static_cast<uint32_t>(
                std::max<uint64_t>(MIN_SLICE_ROWS, clamped / ALIGN_ROWS * ALIGN_ROWS)
            );
        }
    }

private:
    uint32_t slice_rows_ = 65536;
    double units_per_ms_ = 0.0;
};

struct ScanTablePair {
    gpu::DescriptorTable block;
    gpu::DescriptorTable add;
};

} // namespace

struct GpuLodSession::Impl {
    gpu::ComputeDevice device;
    gpu::Queue& queue = this->device.default_queue();
    gpu::Fence fence = this->device.create_fence();
    uint32_t sh_degree = 0;
    uint32_t sh_rest_count = 0;
    size_t cap = 0;
    size_t batch_pages = 1;
    size_t slot_rows = 0;
    size_t size = 0;
    uint32_t cur_buf = 0;
    uint32_t max_groups_x = 65535;
    DispatchPacer pacer;
    storage::ScopedReservation reservation;

    // Cloud ping-pong buffers (split below 2 GiB even at N = 5M, SH4).
    std::array<gpu::Buffer, 2> geom;
    std::array<gpu::Buffer, 2> sh_dc;
    std::array<gpu::Buffer, 2> sh_rest;

    // Step scratch buffers.
    gpu::Buffer knn_idx;
    gpu::Buffer knn_cost_key;
    gpu::Buffer knn_deg;
    gpu::Buffer lbvh_nodes;
    gpu::Buffer best_cost_key;
    gpu::Buffer best_partner;
    gpu::Buffer used_flags;
    gpu::Buffer flags_buf;
    gpu::Buffer offsets_buf;
    gpu::Buffer pair_keys;
    gpu::Buffer pair_u;
    gpu::Buffer pair_v;

    // Prefix-scan and 8-bit LSD radix-sort scratch buffers.
    gpu::Buffer tile_hist_buf;
    gpu::Buffer tile_offsets_buf;
    gpu::Buffer spine1_sums;
    gpu::Buffer spine1_offs;
    gpu::Buffer spine2_sums;
    gpu::Buffer spine2_offs;
    gpu::Buffer dummy_spine;

    // Bounded host-visible batched streaming staging (1 Upload + 1 Readback, H_cpu = 0 B).
    gpu::Buffer upload;
    gpu::Buffer readback;

    // Byte offsets for phase-disjoint aliased subranges inside knn_cost_key and knn_idx.
    size_t off_merged_offs = 0;

    // Pre-compiled compute pipelines (11 kernels).
    gpu::ComputePipeline pipe_scan_block;
    gpu::ComputePipeline pipe_scan_add;
    gpu::ComputePipeline pipe_radix_hist;
    gpu::ComputePipeline pipe_radix_scatter;
    gpu::ComputePipeline pipe_morton;
    gpu::ComputePipeline pipe_lbvh_build;
    gpu::ComputePipeline pipe_knn_query;
    gpu::ComputePipeline pipe_edge_cost;
    gpu::ComputePipeline pipe_match;
    gpu::ComputePipeline pipe_merge_geom;
    gpu::ComputePipeline pipe_emit_next;

    // Pre-bound descriptor tables (zero runtime descriptor pool churn).
    std::array<gpu::DescriptorTable, 2> tbl_morton;
    std::array<gpu::DescriptorTable, 2> tbl_morton_radix_hist;
    std::array<gpu::DescriptorTable, 2> tbl_morton_radix_scatter;
    gpu::DescriptorTable tbl_lbvh_build;
    gpu::DescriptorTable tbl_knn_query;
    std::array<gpu::DescriptorTable, 2> tbl_edge_cost;
    gpu::DescriptorTable tbl_match;
    std::array<gpu::DescriptorTable, 2> tbl_pair_radix_hist;
    gpu::DescriptorTable tbl_pair_radix_scatter_p0;
    gpu::DescriptorTable tbl_pair_radix_scatter_odd;
    gpu::DescriptorTable tbl_pair_radix_scatter_p2;
    std::array<gpu::DescriptorTable, 2> tbl_merge_geom;
    std::array<gpu::DescriptorTable, 2> tbl_emit_next;

    ScanTablePair tbl_hist_scan;
    ScanTablePair tbl_flags_scan;
    ScanTablePair tbl_merged_scan;
    gpu::DescriptorTable tbl_spine1_block;
    gpu::DescriptorTable tbl_spine2_block;
    gpu::DescriptorTable tbl_spine1_add;

    // 2-slot pipelined SubmissionRing state.
    std::array<gpu::CommandList, 2> cmds { this->device.create_commands(), this->device.create_commands() };
    std::array<uint64_t, 2> slot_fence { 0, 0 };
    std::array<uint32_t, 2> slot_units { 0, 0 };
    std::array<std::chrono::steady_clock::time_point, 2> slot_submit_time {};
    uint32_t cur_cmd = 0;
    bool recording = false;
    uint32_t recorded_units = 0;

    Impl(size_t max_rows, uint32_t degree, const std::shared_ptr<storage::TieredCache>& cache)
        : sh_degree(degree),
          sh_rest_count(static_cast<uint32_t>(SH_COUNTS.at(degree))),
          cap(std::max<size_t>(max_rows, 2)),
          batch_pages(compute_batch_pages(this->cap, this->sh_rest_count, cache)),
          slot_rows(std::min<size_t>(this->cap, this->batch_pages * Splat::PAGE_ROWS)),
          pacer(this->device.info().unified_memory) {
        const auto& limits = this->device.limits();
        if (limits.storage_buffer_bindings < 13 || limits.push_constant_bytes < 32 ||
            limits.shared_memory_bytes < 16384 || limits.workgroup_count[0] == 0 ||
            limits.workgroup_count[1] == 0) {
            throw gpu::AllocationFailure("GPU device compute limits are insufficient for LOD pipelines");
        }
        this->max_groups_x = std::min<uint32_t>(65535u, limits.workgroup_count[0]);

        const uint64_t n_cap = static_cast<uint64_t>(this->cap);
        if (n_cap > (1ULL << 30)) {
            throw gpu::AllocationFailure("LOD block row count exceeds 32-bit GPU indexing limit");
        }
        const uint64_t align = std::max<uint64_t>(256ULL, limits.buffer_offset_alignment);

        const uint64_t geom_bytes = 48ULL * n_cap;
        const uint64_t sh_dc_bytes = 12ULL * n_cap;
        const uint64_t sh_rest_bytes = std::max<uint64_t>(4ULL, 4ULL * this->sh_rest_count * n_cap);
        const uint64_t max_pairs_cap = n_cap / 2ULL + 1ULL;
        const uint64_t max_leaves = (n_cap + 15ULL) / 16ULL;
        const uint64_t max_nodes = max_leaves > 1ULL ? (2ULL * max_leaves - 1ULL) : 1ULL;
        const uint64_t max_tiles = (n_cap + RADIX_TILE_ITEMS - 1ULL) / RADIX_TILE_ITEMS;
        const uint64_t max_hist_items = 256ULL * max_tiles;
        const uint64_t max_scan_items = std::max<uint64_t>(n_cap, max_hist_items);
        const uint64_t t1_max = (max_scan_items + SCAN_TILE_ITEMS - 1ULL) / SCAN_TILE_ITEMS;
        const uint64_t t2_max = (t1_max + SCAN_TILE_ITEMS - 1ULL) / SCAN_TILE_ITEMS;
        if (t2_max > SCAN_TILE_ITEMS) {
            throw gpu::AllocationFailure("LOD block row count exceeds 3-level hierarchical scan capacity");
        }

        // Phase-1 & Phase-3 disjoint aligned subranges inside knn_cost_key.
        const uint64_t off_aabb = 0;
        const uint64_t sz_aabb = align_up_u64(6ULL * sizeof(uint32_t), align);
        const uint64_t off_mkeys0 = off_aabb + sz_aabb;
        const uint64_t sz_mkeys0 = align_up_u64(4ULL * n_cap, align);
        const uint64_t off_mvals0 = off_mkeys0 + sz_mkeys0;
        const uint64_t sz_mvals0 = align_up_u64(4ULL * n_cap, align);
        const uint64_t off_mkeys1 = off_mvals0 + sz_mvals0;
        const uint64_t sz_mkeys1 = align_up_u64(4ULL * n_cap, align);
        const uint64_t off_mvals1 = off_mkeys1 + sz_mkeys1;
        const uint64_t sz_mvals1 = align_up_u64(4ULL * n_cap, align);
        const uint64_t off_sorted_pos = off_mvals1 + sz_mvals1;
        const uint64_t sz_sorted_pos = align_up_u64(16ULL * n_cap, align);
        const uint64_t phase1_bytes = off_sorted_pos + sz_sorted_pos;

        const uint64_t off_pkeys_tmp = 0;
        const uint64_t sz_pkeys_tmp = align_up_u64(4ULL * max_pairs_cap, align);
        const uint64_t off_pu_tmp = off_pkeys_tmp + sz_pkeys_tmp;
        const uint64_t sz_pu_tmp = align_up_u64(4ULL * max_pairs_cap, align);
        const uint64_t phase3_bytes = off_pu_tmp + sz_pu_tmp;

        const uint64_t knn_cost_raw_bytes = align_up_u64(64ULL * n_cap, align);
        const uint64_t knn_cost_bytes = std::max({ knn_cost_raw_bytes, phase1_bytes, phase3_bytes });

        // Phase-4 disjoint aligned subranges inside knn_idx.
        const uint64_t off_temp_merged = 0;
        const uint64_t sz_temp_merged = align_up_u64(48ULL * max_pairs_cap, align);
        const uint64_t off_valid_flags = off_temp_merged + sz_temp_merged;
        const uint64_t sz_valid_flags = align_up_u64(4ULL * max_pairs_cap, align);
        const uint64_t off_merged_offs_u64 = off_valid_flags + sz_valid_flags;
        const uint64_t sz_merged_offs = align_up_u64(4ULL * (max_pairs_cap + 1ULL), align);
        const uint64_t phase4_bytes = off_merged_offs_u64 + sz_merged_offs;
        this->off_merged_offs = static_cast<size_t>(off_merged_offs_u64);

        const uint64_t knn_idx_raw_bytes = align_up_u64(64ULL * n_cap, align);
        const uint64_t knn_idx_bytes = std::max(knn_idx_raw_bytes, phase4_bytes);

        const uint64_t knn_deg_bytes = 4ULL * n_cap;
        const uint64_t lbvh_nodes_bytes = 48ULL * max_nodes;
        const uint64_t best_cost_bytes = 4ULL * n_cap;
        const uint64_t best_partner_bytes = 4ULL * n_cap;
        const uint64_t used_flags_bytes = 4ULL * n_cap;
        const uint64_t flags_bytes = 4ULL * n_cap;
        const uint64_t offsets_bytes = 4ULL * (n_cap + 1ULL);
        const uint64_t pair_keys_bytes = 4ULL * max_pairs_cap;
        const uint64_t pair_u_bytes = 4ULL * max_pairs_cap;
        const uint64_t pair_v_bytes = 4ULL * max_pairs_cap;
        const uint64_t tile_hist_bytes = 4ULL * max_hist_items;
        const uint64_t tile_offs_bytes = 4ULL * (max_hist_items + 1ULL);
        const uint64_t spine1_sums_bytes = 4ULL * std::max<uint64_t>(1ULL, t1_max);
        const uint64_t spine1_offs_bytes = 4ULL * (std::max<uint64_t>(1ULL, t1_max) + 1ULL);
        const uint64_t spine2_sums_bytes = 4ULL * std::max<uint64_t>(1ULL, t2_max);
        const uint64_t spine2_offs_bytes = 4ULL * (std::max<uint64_t>(1ULL, t2_max) + 1ULL);
        const uint64_t dummy_spine_bytes = 16ULL;

        const uint64_t max_single_buf = std::max(
            { geom_bytes, sh_dc_bytes, sh_rest_bytes, knn_idx_bytes, knn_cost_bytes, knn_deg_bytes,
                lbvh_nodes_bytes, offsets_bytes, tile_offs_bytes }
        );
        const uint64_t single_limit =
            std::min<uint64_t>(static_cast<uint64_t>(limits.storage_buffer_bytes), MAX_SINGLE_BUFFER_BYTES);
        if (max_single_buf > single_limit) {
            throw gpu::AllocationFailure(
                "Largest LOD GPU buffer (" + utility::format_size(static_cast<size_t>(max_single_buf)) +
                ") exceeds single storage buffer limit (" + utility::format_size(static_cast<size_t>(single_limit)) +
                ")"
            );
        }

        const uint64_t device_bytes =
            2ULL * (geom_bytes + sh_dc_bytes + sh_rest_bytes) + knn_idx_bytes + knn_cost_bytes + knn_deg_bytes +
            lbvh_nodes_bytes + best_cost_bytes + best_partner_bytes + used_flags_bytes + flags_bytes + offsets_bytes +
            pair_keys_bytes + pair_u_bytes + pair_v_bytes + tile_hist_bytes + tile_offs_bytes + spine1_sums_bytes +
            spine1_offs_bytes + spine2_sums_bytes + spine2_offs_bytes + dummy_spine_bytes;

        const uint64_t slot_bytes = std::max<uint64_t>(
            64ULL, static_cast<uint64_t>(this->slot_rows) * (60ULL + 4ULL * this->sh_rest_count)
        );
        const uint64_t staging_bytes = 2ULL * slot_bytes;

        const bool uma = this->device.info().unified_memory;
        const uint64_t reserve_bytes = uma ? (device_bytes + staging_bytes) : staging_bytes;
        if (cache) {
            // Proactively evict L1 pages to L2 disk before querying available UMA/RAM and creating buffers.
            this->reservation = cache->budget().reserve_compute(reserve_bytes);
        }

        const auto gpu_mem = this->device.memory_info();
        const auto sys_mem = storage::query_system_memory();
        if (!gpu_mem.unified_memory) {
            if (device_bytes > pct85(gpu_mem.available_bytes)) {
                throw gpu::AllocationFailure(
                    "LOD GPU workspace (" + utility::format_size(static_cast<size_t>(device_bytes)) +
                    ") exceeds 85% of available VRAM (" + utility::format_size(gpu_mem.available_bytes) + ")"
                );
            }
            if (sys_mem.available_physical_bytes > 0 && staging_bytes > pct85(sys_mem.available_physical_bytes)) {
                throw gpu::AllocationFailure(
                    "LOD host staging (" + utility::format_size(static_cast<size_t>(staging_bytes)) +
                    ") exceeds 85% of available system RAM"
                );
            }
        } else {
            const uint64_t total_uma = device_bytes + staging_bytes;
            if (total_uma > pct85(gpu_mem.available_bytes)) {
                throw gpu::AllocationFailure(
                    "LOD UMA workspace (" + utility::format_size(static_cast<size_t>(total_uma)) +
                    ") exceeds 85% of available GPU budget (" + utility::format_size(gpu_mem.available_bytes) + ")"
                );
            }
            if (sys_mem.available_physical_bytes > 0 && total_uma > pct85(sys_mem.available_physical_bytes)) {
                throw gpu::AllocationFailure(
                    "LOD UMA workspace (" + utility::format_size(static_cast<size_t>(total_uma)) +
                    ") exceeds 85% of available system RAM (" +
                    utility::format_size(static_cast<size_t>(sys_mem.available_physical_bytes)) + ")"
                );
            }
        }

        auto alloc_dev = [&](uint64_t bytes) {
            return this->device.create_buffer(static_cast<size_t>(bytes), Device, /*within_budget=*/true);
        };
        for (size_t b = 0; b < 2; ++b) {
            this->geom[b] = alloc_dev(geom_bytes);
            this->sh_dc[b] = alloc_dev(sh_dc_bytes);
            this->sh_rest[b] = alloc_dev(sh_rest_bytes);
        }
        this->knn_idx = alloc_dev(knn_idx_bytes);
        this->knn_cost_key = alloc_dev(knn_cost_bytes);
        this->knn_deg = alloc_dev(knn_deg_bytes);
        this->lbvh_nodes = alloc_dev(lbvh_nodes_bytes);
        this->best_cost_key = alloc_dev(best_cost_bytes);
        this->best_partner = alloc_dev(best_partner_bytes);
        this->used_flags = alloc_dev(used_flags_bytes);
        this->flags_buf = alloc_dev(flags_bytes);
        this->offsets_buf = alloc_dev(offsets_bytes);
        this->pair_keys = alloc_dev(pair_keys_bytes);
        this->pair_u = alloc_dev(pair_u_bytes);
        this->pair_v = alloc_dev(pair_v_bytes);
        this->tile_hist_buf = alloc_dev(tile_hist_bytes);
        this->tile_offsets_buf = alloc_dev(tile_offs_bytes);
        this->spine1_sums = alloc_dev(spine1_sums_bytes);
        this->spine1_offs = alloc_dev(spine1_offs_bytes);
        this->spine2_sums = alloc_dev(spine2_sums_bytes);
        this->spine2_offs = alloc_dev(spine2_offs_bytes);
        this->dummy_spine = alloc_dev(dummy_spine_bytes);

        this->upload = this->device.create_buffer(static_cast<size_t>(slot_bytes), Upload, /*within_budget=*/true);
        this->readback = this->device.create_buffer(static_cast<size_t>(slot_bytes), Readback, /*within_budget=*/true);

        // Compile all 11 compute pipelines once.
        this->pipe_scan_block = this->device.create_pipeline(
            { "scan_block", shaders::scan_block, { Read, ReadWrite, ReadWrite }, sizeof(ScanBlockPush) }
        );
        this->pipe_scan_add = this->device.create_pipeline(
            { "scan_add", shaders::scan_add, { Read, ReadWrite }, sizeof(ScanAddPush) }
        );
        this->pipe_radix_hist = this->device.create_pipeline(
            { "radix_hist", shaders::radix_hist, { Read, ReadWrite }, sizeof(RadixPush) }
        );
        this->pipe_radix_scatter = this->device.create_pipeline(
            { "radix_scatter", shaders::radix_scatter, { Read, Read, Read, ReadWrite, ReadWrite }, sizeof(RadixPush) }
        );
        this->pipe_morton = this->device.create_pipeline(
            { "lod_morton", shaders::lod_morton, { Read, ReadWrite, ReadWrite, ReadWrite, ReadWrite },
                sizeof(MortonPush) }
        );
        this->pipe_lbvh_build = this->device.create_pipeline(
            { "lod_lbvh_build", shaders::lod_lbvh_build, { Read, Read, ReadWrite }, sizeof(LbvhBuildPush) }
        );
        this->pipe_knn_query = this->device.create_pipeline(
            { "lod_knn_query", shaders::lod_knn_query, { Read, Read, ReadWrite, ReadWrite }, sizeof(KnnQueryPush) }
        );
        this->pipe_edge_cost = this->device.create_pipeline(
            { "lod_edge_cost", shaders::lod_edge_cost, { Read, Read, Read, Read, Read, ReadWrite },
                sizeof(EdgeCostPush) }
        );
        this->pipe_match = this->device.create_pipeline(
            { "lod_match", shaders::lod_match,
                { Read, Read, Read, ReadWrite, ReadWrite, ReadWrite, ReadWrite, Read, ReadWrite, ReadWrite,
                    ReadWrite },
                sizeof(MatchPush) }
        );
        this->pipe_merge_geom = this->device.create_pipeline(
            { "lod_merge_geom", shaders::lod_merge_geom, { Read, Read, Read, ReadWrite, ReadWrite },
                sizeof(MergeGeomPush) }
        );
        this->pipe_emit_next = this->device.create_pipeline(
            { "lod_emit_next", shaders::lod_emit_next,
                { Read, Read, Read, Read, Read, Read, Read, Read, Read, Read, ReadWrite, ReadWrite, ReadWrite },
                sizeof(EmitNextPush) }
        );

        // Named BufferRange views for phase-aliased subranges.
        const gpu::BufferRange rng_aabb {
            &this->knn_cost_key, static_cast<size_t>(off_aabb), static_cast<size_t>(sz_aabb)
        };
        const gpu::BufferRange rng_mkeys0 {
            &this->knn_cost_key, static_cast<size_t>(off_mkeys0), static_cast<size_t>(sz_mkeys0)
        };
        const gpu::BufferRange rng_mvals0 {
            &this->knn_cost_key, static_cast<size_t>(off_mvals0), static_cast<size_t>(sz_mvals0)
        };
        const gpu::BufferRange rng_mkeys1 {
            &this->knn_cost_key, static_cast<size_t>(off_mkeys1), static_cast<size_t>(sz_mkeys1)
        };
        const gpu::BufferRange rng_mvals1 {
            &this->knn_cost_key, static_cast<size_t>(off_mvals1), static_cast<size_t>(sz_mvals1)
        };
        const gpu::BufferRange rng_sorted_pos {
            &this->knn_cost_key, static_cast<size_t>(off_sorted_pos), static_cast<size_t>(sz_sorted_pos)
        };
        const gpu::BufferRange rng_pkeys_tmp {
            &this->knn_cost_key, static_cast<size_t>(off_pkeys_tmp), static_cast<size_t>(sz_pkeys_tmp)
        };
        const gpu::BufferRange rng_pu_tmp {
            &this->knn_cost_key, static_cast<size_t>(off_pu_tmp), static_cast<size_t>(sz_pu_tmp)
        };
        const gpu::BufferRange rng_temp_merged {
            &this->knn_idx, static_cast<size_t>(off_temp_merged), static_cast<size_t>(sz_temp_merged)
        };
        const gpu::BufferRange rng_valid_flags {
            &this->knn_idx, static_cast<size_t>(off_valid_flags), static_cast<size_t>(sz_valid_flags)
        };
        const gpu::BufferRange rng_merged_offs {
            &this->knn_idx, static_cast<size_t>(off_merged_offs_u64), static_cast<size_t>(sz_merged_offs)
        };
        const gpu::BufferRange rng_knn_idx_raw { &this->knn_idx, 0, static_cast<size_t>(knn_idx_raw_bytes) };
        const gpu::BufferRange rng_knn_cost_raw { &this->knn_cost_key, 0, static_cast<size_t>(knn_cost_raw_bytes) };

        auto mk_table = [&](const gpu::ComputePipeline& pipe, std::initializer_list<gpu::BufferRange> ranges) {
            return this->device.create_descriptor_table(pipe, std::span(ranges.begin(), ranges.size()));
        };

        for (size_t b = 0; b < 2; ++b) {
            this->tbl_morton[b] = mk_table(
                this->pipe_morton,
                { { &this->geom[b] }, rng_aabb, rng_mkeys0, rng_mvals0, rng_sorted_pos }
            );
            this->tbl_edge_cost[b] = mk_table(
                this->pipe_edge_cost,
                { { &this->geom[b] }, { &this->sh_dc[b] }, { &this->sh_rest[b] }, rng_knn_idx_raw,
                    { &this->knn_deg }, rng_knn_cost_raw }
            );
            this->tbl_merge_geom[b] = mk_table(
                this->pipe_merge_geom,
                { { &this->geom[b] }, { &this->pair_u }, { &this->pair_v }, rng_temp_merged, rng_valid_flags }
            );
            const size_t dst_b = 1 - b;
            this->tbl_emit_next[b] = mk_table(
                this->pipe_emit_next,
                { { &this->geom[b] }, { &this->sh_dc[b] }, { &this->sh_rest[b] }, { &this->pair_u },
                    { &this->pair_v }, rng_temp_merged, rng_valid_flags, rng_merged_offs, { &this->flags_buf },
                    { &this->offsets_buf }, { &this->geom[dst_b] }, { &this->sh_dc[dst_b] },
                    { &this->sh_rest[dst_b] } }
            );
        }

        this->tbl_morton_radix_hist[0] = mk_table(this->pipe_radix_hist, { rng_mkeys0, { &this->tile_hist_buf } });
        this->tbl_morton_radix_hist[1] = mk_table(this->pipe_radix_hist, { rng_mkeys1, { &this->tile_hist_buf } });
        this->tbl_morton_radix_scatter[0] = mk_table(
            this->pipe_radix_scatter,
            { rng_mkeys0, rng_mvals0, { &this->tile_offsets_buf }, rng_mkeys1, rng_mvals1 }
        );
        this->tbl_morton_radix_scatter[1] = mk_table(
            this->pipe_radix_scatter,
            { rng_mkeys1, rng_mvals1, { &this->tile_offsets_buf }, rng_mkeys0, rng_mvals0 }
        );

        this->tbl_lbvh_build = mk_table(
            this->pipe_lbvh_build,
            { rng_mkeys0, rng_sorted_pos, { &this->lbvh_nodes } }
        );
        this->tbl_knn_query = mk_table(
            this->pipe_knn_query,
            { rng_sorted_pos, { &this->lbvh_nodes }, rng_knn_idx_raw, { &this->knn_deg } }
        );
        this->tbl_match = mk_table(
            this->pipe_match,
            { rng_knn_idx_raw, { &this->knn_deg }, rng_knn_cost_raw, { &this->best_cost_key },
                { &this->best_partner }, { &this->used_flags }, { &this->flags_buf }, { &this->offsets_buf },
                { &this->pair_keys }, { &this->pair_u }, { &this->pair_v } }
        );

        this->tbl_pair_radix_hist[0] =
            mk_table(this->pipe_radix_hist, { { &this->pair_keys }, { &this->tile_hist_buf } });
        this->tbl_pair_radix_hist[1] =
            mk_table(this->pipe_radix_hist, { rng_pkeys_tmp, { &this->tile_hist_buf } });
        this->tbl_pair_radix_scatter_p0 = mk_table(
            this->pipe_radix_scatter,
            { { &this->pair_keys }, { &this->pair_u }, { &this->tile_offsets_buf }, rng_pkeys_tmp, rng_pu_tmp }
        );
        this->tbl_pair_radix_scatter_odd = mk_table(
            this->pipe_radix_scatter,
            { rng_pkeys_tmp, rng_pu_tmp, { &this->tile_offsets_buf }, { &this->pair_keys }, { &this->offsets_buf } }
        );
        this->tbl_pair_radix_scatter_p2 = mk_table(
            this->pipe_radix_scatter,
            { { &this->pair_keys }, { &this->offsets_buf }, { &this->tile_offsets_buf }, rng_pkeys_tmp, rng_pu_tmp }
        );

        this->tbl_hist_scan = {
            .block = mk_table(
                this->pipe_scan_block,
                { { &this->tile_hist_buf }, { &this->tile_offsets_buf }, { &this->spine1_sums } }
            ),
            .add = mk_table(this->pipe_scan_add, { { &this->spine1_offs }, { &this->tile_offsets_buf } }),
        };
        this->tbl_flags_scan = {
            .block = mk_table(
                this->pipe_scan_block,
                { { &this->flags_buf }, { &this->offsets_buf }, { &this->spine1_sums } }
            ),
            .add = mk_table(this->pipe_scan_add, { { &this->spine1_offs }, { &this->offsets_buf } }),
        };
        this->tbl_merged_scan = {
            .block = mk_table(
                this->pipe_scan_block,
                { rng_valid_flags, rng_merged_offs, { &this->spine1_sums } }
            ),
            .add = mk_table(this->pipe_scan_add, { { &this->spine1_offs }, rng_merged_offs }),
        };
        this->tbl_spine1_block = mk_table(
            this->pipe_scan_block,
            { { &this->spine1_sums }, { &this->spine1_offs }, { &this->spine2_sums } }
        );
        this->tbl_spine2_block = mk_table(
            this->pipe_scan_block,
            { { &this->spine2_sums }, { &this->spine2_offs }, { &this->dummy_spine } }
        );
        this->tbl_spine1_add = mk_table(
            this->pipe_scan_add,
            { { &this->spine2_offs }, { &this->spine1_offs } }
        );
    }

    ~Impl() { this->drain_quietly(); }

    void drain_quietly() noexcept {
        try {
            if (this->recording) {
                this->cmds[this->cur_cmd].reset();
                this->recording = false;
                this->recorded_units = 0;
            }
            const uint64_t latest = std::max(this->slot_fence[0], this->slot_fence[1]);
            if (latest != 0) {
                this->queue.wait_cpu(this->fence, latest);
                for (size_t s = 0; s < 2; ++s) {
                    if (this->slot_fence[s] != 0) {
                        this->cmds[s].reset();
                        this->slot_fence[s] = 0;
                        this->slot_units[s] = 0;
                    }
                }
            }
        } catch (...) {
            gpu::drain_quietly(this->queue);
        }
    }

    DispatchGrid grid_for_groups(uint32_t total_groups) const noexcept {
        if (total_groups == 0) {
            return { { 0, 1, 1 }, 1 };
        }
        if (total_groups <= this->max_groups_x) {
            return { { total_groups, 1, 1 }, total_groups };
        }
        const uint32_t gx = this->max_groups_x;
        const uint32_t gy = (total_groups + gx - 1u) / gx;
        return { { gx, gy, 1 }, gx };
    }

    DispatchGrid grid_for_items(uint32_t count, uint32_t wg_size) const noexcept {
        if (count == 0) {
            return { { 0, 1, 1 }, 1 };
        }
        return this->grid_for_groups((count + wg_size - 1u) / wg_size);
    }

    void wait_slot(uint32_t slot) {
        const uint64_t fv = this->slot_fence[slot];
        if (fv == 0) {
            return;
        }
        const bool busy = this->fence.completed_value() < fv;
        const auto wait_start = std::chrono::steady_clock::now();
        if (busy) {
            this->queue.wait_cpu(this->fence, fv);
        }
        const auto finish = busy ? std::chrono::steady_clock::now() : wait_start;
        const uint32_t other = slot ^ 1u;
        if (busy && this->slot_fence[other] > fv) {
            this->slot_submit_time[other] = std::max(this->slot_submit_time[other], finish);
        }
        if (this->slot_units[slot] > 0) {
            this->pacer.observe(
                this->slot_units[slot], finish - this->slot_submit_time[slot], finish - wait_start
            );
        }
        this->cmds[slot].reset();
        this->slot_fence[slot] = 0;
        this->slot_units[slot] = 0;
    }

    gpu::CommandList& cmd() {
        if (!this->recording) {
            this->wait_slot(this->cur_cmd);
            this->cmds[this->cur_cmd].begin();
            this->recording = true;
            this->recorded_units = 0;
        }
        return this->cmds[this->cur_cmd];
    }

    void submit_ring(bool drain) {
        if (this->recording) {
            const uint32_t slot = this->cur_cmd;
            this->cmds[slot].end();
            this->recording = false;
            const auto now = std::chrono::steady_clock::now();
            const uint64_t fv = this->queue.submit(this->cmds[slot], this->fence);
            this->slot_fence[slot] = fv;
            this->slot_units[slot] = this->recorded_units;
            this->slot_submit_time[slot] = now;
            this->recorded_units = 0;
            this->cur_cmd ^= 1u;
        }
        if (drain) {
            const uint32_t first = (this->slot_fence[0] <= this->slot_fence[1]) ? 0u : 1u;
            this->wait_slot(first);
            this->wait_slot(first ^ 1u);
        } else {
            // Retire only the alternate slot we will record into next, keeping the just-submitted slot in flight.
            this->wait_slot(this->cur_cmd);
        }
    }

    template<typename PushT>
    void record_dispatch(
        const gpu::ComputePipeline& pipe,
        const gpu::DescriptorTable& table,
        const PushT& push,
        std::array<uint32_t, 3> groups
    ) {
        auto& c = this->cmd();
        c.bind_pipeline(pipe);
        c.bind_descriptor_table(table);
        c.push_constants(std::as_bytes(std::span(&push, 1)));
        c.dispatch(groups);
    }

    template<typename RecordSliceFn>
    void dispatch_paced(uint32_t total_items, uint32_t unit_weight, RecordSliceFn&& record_slice) {
        uint32_t offset = 0;
        while (offset < total_items) {
            const uint32_t slice_cap = std::max<uint32_t>(1u, this->pacer.slice_rows() / std::max<uint32_t>(1u, unit_weight));
            if (this->recorded_units >= this->pacer.slice_rows()) {
                this->submit_ring(/*drain=*/false);
            }
            const uint32_t rem_units =
                this->pacer.slice_rows() > this->recorded_units ? (this->pacer.slice_rows() - this->recorded_units)
                                                                : slice_cap;
            const uint32_t max_take = std::max<uint32_t>(
                DispatchPacer::ALIGN_ROWS, rem_units / std::max<uint32_t>(1u, unit_weight)
            );
            const uint32_t take = std::min(total_items - offset, std::min(slice_cap, max_take));
            record_slice(offset, take);
            this->recorded_units += take * std::max<uint32_t>(1u, unit_weight);
            offset += take;
            if (offset < total_items && this->recorded_units >= this->pacer.slice_rows()) {
                this->submit_ring(/*drain=*/false);
            }
        }
    }

    void encode_exclusive_scan(const ScanTablePair& target, uint32_t count, bool write_total) {
        if (count == 0) {
            return;
        }
        const uint32_t t1 = (count + SCAN_TILE_ITEMS - 1u) / SCAN_TILE_ITEMS;
        const auto g1 = this->grid_for_groups(t1);
        const uint32_t wt = write_total ? 1u : 0u;
        if (t1 == 1u) {
            this->record_dispatch(
                this->pipe_scan_block, target.block, ScanBlockPush { count, g1.groups_x, 0u, wt }, g1.groups
            );
            return;
        }
        this->record_dispatch(
            this->pipe_scan_block, target.block, ScanBlockPush { count, g1.groups_x, 1u, wt }, g1.groups
        );
        const uint32_t t2 = (t1 + SCAN_TILE_ITEMS - 1u) / SCAN_TILE_ITEMS;
        const auto g2 = this->grid_for_groups(t2);
        if (t2 == 1u) {
            this->record_dispatch(
                this->pipe_scan_block, this->tbl_spine1_block, ScanBlockPush { t1, g2.groups_x, 0u, 0u }, g2.groups
            );
        } else {
            this->record_dispatch(
                this->pipe_scan_block, this->tbl_spine1_block, ScanBlockPush { t1, g2.groups_x, 1u, 0u }, g2.groups
            );
            const uint32_t t3 = (t2 + SCAN_TILE_ITEMS - 1u) / SCAN_TILE_ITEMS;
            const auto g3 = this->grid_for_groups(t3);
            this->record_dispatch(
                this->pipe_scan_block, this->tbl_spine2_block, ScanBlockPush { t2, g3.groups_x, 0u, 0u }, g3.groups
            );
            this->record_dispatch(
                this->pipe_scan_add, this->tbl_spine1_add, ScanAddPush { t1, t2, g2.groups_x, 0u }, g2.groups
            );
        }
        this->record_dispatch(
            this->pipe_scan_add, target.add, ScanAddPush { count, t1, g1.groups_x, wt }, g1.groups
        );
    }

    void encode_morton_radix_sort(uint32_t count) {
        const uint32_t num_tiles = (count + RADIX_TILE_ITEMS - 1u) / RADIX_TILE_ITEMS;
        const auto g = this->grid_for_groups(num_tiles);
        const uint32_t hist_items = 256u * num_tiles;
        for (uint32_t pass = 0; pass < 4u; ++pass) {
            const uint32_t ping = pass & 1u;
            const RadixPush push { count, num_tiles, pass * 8u, g.groups_x };
            this->record_dispatch(this->pipe_radix_hist, this->tbl_morton_radix_hist[ping], push, g.groups);
            this->encode_exclusive_scan(this->tbl_hist_scan, hist_items, /*write_total=*/false);
            this->record_dispatch(this->pipe_radix_scatter, this->tbl_morton_radix_scatter[ping], push, g.groups);
        }
    }

    void encode_pair_radix_sort(uint32_t total_pairs) {
        const uint32_t num_tiles = (total_pairs + RADIX_TILE_ITEMS - 1u) / RADIX_TILE_ITEMS;
        const auto g = this->grid_for_groups(num_tiles);
        const uint32_t hist_items = 256u * num_tiles;
        const std::array<const gpu::DescriptorTable*, 4> scatter_tables {
            &this->tbl_pair_radix_scatter_p0,
            &this->tbl_pair_radix_scatter_odd,
            &this->tbl_pair_radix_scatter_p2,
            &this->tbl_pair_radix_scatter_odd,
        };
        for (uint32_t pass = 0; pass < 4u; ++pass) {
            const RadixPush push { total_pairs, num_tiles, pass * 8u, g.groups_x };
            this->record_dispatch(this->pipe_radix_hist, this->tbl_pair_radix_hist[pass & 1u], push, g.groups);
            this->encode_exclusive_scan(this->tbl_hist_scan, hist_items, /*write_total=*/false);
            this->record_dispatch(this->pipe_radix_scatter, *scatter_tables[pass], push, g.groups);
        }
    }

    size_t load_pruned_splat(const Splat& input, bool sanitize_scales) {
        this->submit_ring(/*drain=*/true);
        const size_t pages = input.page_count();
        if (pages == 0) {
            this->size = 0;
            this->cur_buf = 0;
            return 0;
        }

        constexpr size_t SLICE_ROWS = 4096;
        struct PackSlice {
            size_t window_idx;
            size_t row_begin;
            size_t row_end;
        };

        auto valid_scale = [](float v) noexcept { return std::isfinite(v) && v > 0.0f; };
        const size_t workers = compute_stream_workers(input);
        const size_t step_pages = std::max<size_t>(1, std::min(this->batch_pages, workers));
        const size_t sh_rest_sz = this->sh_rest_count;
        size_t running_dst_row = 0;

        try {
            for (size_t p_begin = 0; p_begin < pages; p_begin += step_pages) {
                const size_t p_end = std::min(pages, p_begin + step_pages);
                const size_t window_pages = p_end - p_begin;

                // 1) Pin each page in the window once (ColAll) in parallel across window_pages.
                std::vector<SplatChunkReadView> pinned(window_pages);
                if (window_pages > 1) {
                    utility::threading::parallel_chunks(
                        window_pages,
                        1,
                        [&](size_t wb, size_t we) {
                            for (size_t w = wb; w < we; ++w) {
                                pinned[w] = input.pin_read_chunk(p_begin + w, ColAll, storage::PinHint::Streaming);
                            }
                        },
                        window_pages
                    );
                } else {
                    pinned[0] = input.pin_read_chunk(p_begin, ColAll, storage::PinHint::Streaming);
                }

                // 2) Subdivide the pinned window into 4096-row slices (16..256 slices per window).
                std::vector<PackSlice> slices;
                slices.reserve(window_pages * ((Splat::PAGE_ROWS + SLICE_ROWS - 1) / SLICE_ROWS));
                for (size_t w = 0; w < window_pages; ++w) {
                    const size_t n = pinned[w].count();
                    for (size_t rb = 0; rb < n; rb += SLICE_ROWS) {
                        slices.push_back(PackSlice { w, rb, std::min(n, rb + SLICE_ROWS) });
                    }
                }
                const size_t num_slices = slices.size();
                if (num_slices == 0) {
                    continue;
                }

                // 3) Count kept rows per slice in parallel purely in L1 on already-pinned chunks.
                std::vector<size_t> slice_offsets(num_slices + 1, 0);
                utility::threading::parallel_chunks(
                    num_slices,
                    1,
                    [&](size_t sb, size_t se) {
                        for (size_t s = sb; s < se; ++s) {
                            const auto& sl = slices[s];
                            const auto& chunk = pinned[sl.window_idx];
                            const auto alphas = chunk.alpha();
                            size_t kept = 0;
                            if (sanitize_scales) {
                                for (size_t i = sl.row_begin; i < sl.row_end; ++i) {
                                    const float alpha = alphas[i];
                                    if (std::isfinite(alpha) && alpha >= OPACITY_PRUNE_THRESHOLD) {
                                        ++kept;
                                    }
                                }
                            } else {
                                const auto sxs = chunk.scale_x();
                                const auto sys = chunk.scale_y();
                                const auto szs = chunk.scale_z();
                                for (size_t i = sl.row_begin; i < sl.row_end; ++i) {
                                    const float alpha = alphas[i];
                                    if (valid_scale(sxs[i]) && valid_scale(sys[i]) && valid_scale(szs[i]) &&
                                        std::isfinite(alpha) && alpha >= OPACITY_PRUNE_THRESHOLD) {
                                        ++kept;
                                    }
                                }
                            }
                            slice_offsets[s + 1] = kept;
                        }
                    }
                );

                for (size_t s = 0; s < num_slices; ++s) {
                    slice_offsets[s + 1] += slice_offsets[s];
                }
                const size_t batch_kept = slice_offsets[num_slices];
                if (batch_kept == 0) {
                    continue;
                }
                if (batch_kept > this->cap - running_dst_row) {
                    throw std::runtime_error("Pruned Splat row count exceeds GpuLodSession capacity");
                }
                assert(batch_kept <= this->slot_rows);

                // 4) Wait for previous upload slot, then pack all slices across all pool threads.
                this->wait_slot(0);

                std::byte* raw = this->upload.mapped_data();
                const size_t geom_part = batch_kept * 48;
                const size_t dc_part = batch_kept * 12;
                const size_t rest_part = batch_kept * sh_rest_sz * sizeof(float);
                float* geom_base = reinterpret_cast<float*>(raw);
                float* dc_base = reinterpret_cast<float*>(raw + geom_part);
                float* rest_base = reinterpret_cast<float*>(raw + geom_part + dc_part);

                utility::threading::parallel_chunks(
                    num_slices,
                    1,
                    [&](size_t sb, size_t se) {
                        for (size_t s = sb; s < se; ++s) {
                            const size_t slice_dst = slice_offsets[s];
                            const size_t slice_kept = slice_offsets[s + 1] - slice_dst;
                            if (slice_kept == 0) {
                                continue;
                            }
                            const auto& sl = slices[s];
                            const auto& chunk = pinned[sl.window_idx];
                            const size_t slice_len = sl.row_end - sl.row_begin;

                            float* geom_dst = geom_base + slice_dst * 12;
                            float* dc_dst = dc_base + slice_dst * 3;
                            float* rest_dst = rest_base + slice_dst * sh_rest_sz;

                            const auto xs = chunk.x();
                            const auto ys = chunk.y();
                            const auto zs = chunk.z();
                            const auto alphas = chunk.alpha();
                            const auto sxs = chunk.scale_x();
                            const auto sys = chunk.scale_y();
                            const auto szs = chunk.scale_z();
                            const auto qxs = chunk.quat_x();
                            const auto qys = chunk.quat_y();
                            const auto qzs = chunk.quat_z();
                            const auto qws = chunk.quat_w();
                            const auto rs = chunk.red();
                            const auto gs = chunk.green();
                            const auto bs = chunk.blue();
                            const auto sh_src = chunk.sh_rest();

                            if (slice_kept == slice_len && !sanitize_scales) {
                                for (size_t k = 0; k < slice_len; ++k) {
                                    const size_t i = sl.row_begin + k;
                                    float* g = geom_dst + k * 12;
                                    g[0] = xs[i];
                                    g[1] = ys[i];
                                    g[2] = zs[i];
                                    g[3] = alphas[i];
                                    g[4] = sxs[i];
                                    g[5] = sys[i];
                                    g[6] = szs[i];
                                    g[7] = 0.0f;
                                    g[8] = qxs[i];
                                    g[9] = qys[i];
                                    g[10] = qzs[i];
                                    g[11] = qws[i];
                                    float* dc = dc_dst + k * 3;
                                    dc[0] = rs[i];
                                    dc[1] = gs[i];
                                    dc[2] = bs[i];
                                }
                                if (sh_rest_sz > 0) {
                                    std::memcpy(
                                        rest_dst,
                                        sh_src.data() + sl.row_begin * sh_rest_sz,
                                        slice_len * sh_rest_sz * sizeof(float)
                                    );
                                }
                            } else {
                                size_t k = 0;
                                for (size_t i = sl.row_begin; i < sl.row_end; ++i) {
                                    const float alpha = alphas[i];
                                    if (!std::isfinite(alpha) || alpha < OPACITY_PRUNE_THRESHOLD) {
                                        continue;
                                    }
                                    float sx = sxs[i];
                                    float sy = sys[i];
                                    float sz = szs[i];
                                    const bool ok_x = valid_scale(sx);
                                    const bool ok_y = valid_scale(sy);
                                    const bool ok_z = valid_scale(sz);
                                    if (!ok_x || !ok_y || !ok_z) {
                                        if (!sanitize_scales) {
                                            continue;
                                        }
                                        if (!ok_x) {
                                            sx = 1e-6f;
                                        }
                                        if (!ok_y) {
                                            sy = 1e-6f;
                                        }
                                        if (!ok_z) {
                                            sz = 1e-6f;
                                        }
                                    }
                                    float* g = geom_dst + k * 12;
                                    g[0] = xs[i];
                                    g[1] = ys[i];
                                    g[2] = zs[i];
                                    g[3] = alpha;
                                    g[4] = sx;
                                    g[5] = sy;
                                    g[6] = sz;
                                    g[7] = 0.0f;
                                    g[8] = qxs[i];
                                    g[9] = qys[i];
                                    g[10] = qzs[i];
                                    g[11] = qws[i];
                                    float* dc = dc_dst + k * 3;
                                    dc[0] = rs[i];
                                    dc[1] = gs[i];
                                    dc[2] = bs[i];
                                    if (sh_rest_sz > 0) {
                                        std::memcpy(
                                            rest_dst + k * sh_rest_sz,
                                            sh_src.data() + i * sh_rest_sz,
                                            sh_rest_sz * sizeof(float)
                                        );
                                    }
                                    ++k;
                                }
                                assert(k == slice_kept);
                            }
                        }
                    }
                );

                // 5) Unpin window, flush upload, submit async GPU copy (overlaps next window's pin/count).
                pinned.clear();
                this->upload.flush();
                this->cmds[0].begin();
                this->cmds[0].copy(this->upload, this->geom[0], geom_part, 0, running_dst_row * 48);
                this->cmds[0].copy(this->upload, this->sh_dc[0], dc_part, geom_part, running_dst_row * 12);
                if (rest_part > 0) {
                    this->cmds[0].copy(
                        this->upload, this->sh_rest[0], rest_part, geom_part + dc_part,
                        running_dst_row * sh_rest_sz * sizeof(float)
                    );
                }
                this->cmds[0].end();
                this->slot_fence[0] = this->queue.submit(this->cmds[0], this->fence);
                this->slot_units[0] = 0;
                running_dst_row += batch_kept;
            }
            this->wait_slot(0);
            this->cur_cmd = 0;
        } catch (...) {
            this->drain_quietly();
            throw;
        }

        this->size = running_dst_row;
        this->cur_buf = 0;
        return running_dst_row;
    }

    void reduce_inplace(size_t block_id, size_t target_count, float scale_boost) {
        constexpr uint32_t knn_k = 16;
        const auto sample0 = make_gaussian_sample0_f32();
        size_t step = 0;

        try {
            while (this->size > target_count && step < MAX_REDUCE_STEPS) {
                if (this->size < 2) {
                    break;
                }
                const uint32_t n = static_cast<uint32_t>(this->size);
                const uint32_t k_eff = std::min<uint32_t>(knn_k, n - 1u);
                const uint32_t max_pairs = static_cast<uint32_t>(this->size - target_count);
                const uint32_t num_leaves = (n + 15u) / 16u;
                const uint32_t total_nodes = num_leaves > 1u ? (2u * num_leaves - 1u) : 1u;
                const uint32_t cb = this->cur_buf;

                // Phase 1: Morton AABB -> 30-bit Morton encode -> 4-pass LSD radix sort -> Karras LBVH -> KNN query.
                const auto g_morton = this->grid_for_items(n, 256);
                this->record_dispatch(
                    this->pipe_morton, this->tbl_morton[cb], MortonPush { n, 0u, 1u, 0u }, { 1, 1, 1 }
                );
                this->record_dispatch(
                    this->pipe_morton, this->tbl_morton[cb], MortonPush { n, 1u, g_morton.groups_x, 0u },
                    g_morton.groups
                );
                this->record_dispatch(
                    this->pipe_morton, this->tbl_morton[cb], MortonPush { n, 2u, g_morton.groups_x, 0u },
                    g_morton.groups
                );
                this->encode_morton_radix_sort(n);
                this->record_dispatch(
                    this->pipe_morton, this->tbl_morton[cb], MortonPush { n, 3u, g_morton.groups_x, 0u },
                    g_morton.groups
                );

                const auto g_lbvh0 = this->grid_for_items(total_nodes, 128);
                this->record_dispatch(
                    this->pipe_lbvh_build, this->tbl_lbvh_build,
                    LbvhBuildPush { n, num_leaves, 0u, g_lbvh0.groups_x }, g_lbvh0.groups
                );
                if (num_leaves > 1u) {
                    const auto g_lbvh1 = this->grid_for_items(num_leaves, 128);
                    this->record_dispatch(
                        this->pipe_lbvh_build, this->tbl_lbvh_build,
                        LbvhBuildPush { n, num_leaves, 1u, g_lbvh1.groups_x }, g_lbvh1.groups
                    );
                }

                this->dispatch_paced(n, 2u, [&](uint32_t slice_off, uint32_t slice_cnt) {
                    const auto g_knn = this->grid_for_items(slice_cnt, 64);
                    this->record_dispatch(
                        this->pipe_knn_query, this->tbl_knn_query,
                        KnnQueryPush { n, num_leaves, k_eff, slice_off, slice_cnt, g_knn.groups_x }, g_knn.groups
                    );
                });

                // Phase 2: Pure-FP32 edge cost evaluation over incident KNN edges.
                this->dispatch_paced(n, 1u, [&](uint32_t slice_off, uint32_t slice_cnt) {
                    const auto g_cost = this->grid_for_items(slice_cnt, 128);
                    this->record_dispatch(
                        this->pipe_edge_cost, this->tbl_edge_cost[cb],
                        EdgeCostPush { n, this->sh_rest_count, slice_off, slice_cnt, g_cost.groups_x, sample0[0],
                            sample0[1], sample0[2] },
                        g_cost.groups
                    );
                });

                // Phase 3: Zero-sync 6-round deterministic mutual-minimum handshake in 1 command list.
                const auto g_match_n = this->grid_for_items(n, 128);
                this->record_dispatch(
                    this->pipe_match, this->tbl_match, MatchPush { n, max_pairs, 0u, 0u, g_match_n.groups_x },
                    g_match_n.groups
                );
                for (uint32_t round = 0; round < 6u; ++round) {
                    for (uint32_t mode = 1u; mode <= 4u; ++mode) {
                        this->record_dispatch(
                            this->pipe_match, this->tbl_match,
                            MatchPush { n, max_pairs, round, mode, g_match_n.groups_x }, g_match_n.groups
                        );
                    }
                }
                this->encode_exclusive_scan(this->tbl_flags_scan, n, /*write_total=*/true);
                this->cmd().copy(
                    this->offsets_buf, this->readback, sizeof(uint32_t), static_cast<size_t>(n) * sizeof(uint32_t), 0
                );
                this->submit_ring(/*drain=*/true);

                uint32_t total_pairs = 0;
                this->readback.read_into(std::as_writable_bytes(std::span(&total_pairs, 1)), 0);
                if (total_pairs == 0) {
                    break;
                }

                this->record_dispatch(
                    this->pipe_match, this->tbl_match,
                    MatchPush { n, max_pairs, total_pairs, 5u, g_match_n.groups_x }, g_match_n.groups
                );

                uint32_t active_pairs = total_pairs;
                if (total_pairs > max_pairs) {
                    this->encode_pair_radix_sort(total_pairs);
                    const auto g_cap = this->grid_for_items(total_pairs, 128);
                    this->record_dispatch(
                        this->pipe_match, this->tbl_match,
                        MatchPush { n, max_pairs, total_pairs, 6u, g_cap.groups_x }, g_cap.groups
                    );
                    active_pairs = max_pairs;
                }

                // Phase 4: 7x3 One-Sided Quaternion-Jacobi SVD merge + hole-free two-stage compaction.
                this->dispatch_paced(active_pairs, 1u, [&](uint32_t slice_off, uint32_t slice_cnt) {
                    const auto g_merge = this->grid_for_items(slice_cnt, 128);
                    this->record_dispatch(
                        this->pipe_merge_geom, this->tbl_merge_geom[cb],
                        MergeGeomPush { active_pairs, slice_off, slice_cnt, g_merge.groups_x, scale_boost },
                        g_merge.groups
                    );
                });
                this->encode_exclusive_scan(this->tbl_merged_scan, active_pairs, /*write_total=*/true);

                this->record_dispatch(
                    this->pipe_match, this->tbl_match,
                    MatchPush { n, max_pairs, active_pairs, 7u, g_match_n.groups_x }, g_match_n.groups
                );
                this->encode_exclusive_scan(this->tbl_flags_scan, n, /*write_total=*/true);

                this->cmd().copy(
                    this->knn_idx, this->readback, sizeof(uint32_t),
                    this->off_merged_offs + static_cast<size_t>(active_pairs) * sizeof(uint32_t), 0
                );
                this->cmd().copy(
                    this->offsets_buf, this->readback, sizeof(uint32_t),
                    static_cast<size_t>(n) * sizeof(uint32_t), sizeof(uint32_t)
                );
                this->submit_ring(/*drain=*/true);

                std::array<uint32_t, 2> next_counts { 0, 0 };
                this->readback.read_into(std::as_writable_bytes(std::span(next_counts)), 0);
                const uint32_t total_valid_merged = next_counts[0];
                const uint32_t total_unused = next_counts[1];
                const size_t next_n = static_cast<size_t>(total_valid_merged) + static_cast<size_t>(total_unused);

                if (total_valid_merged > 0) {
                    this->dispatch_paced(active_pairs, 1u, [&](uint32_t slice_off, uint32_t slice_cnt) {
                        const auto g_emit0 = this->grid_for_items(slice_cnt, 128);
                        this->record_dispatch(
                            this->pipe_emit_next, this->tbl_emit_next[cb],
                            EmitNextPush { n, active_pairs, this->sh_rest_count, slice_off, slice_cnt, 0u,
                                g_emit0.groups_x },
                            g_emit0.groups
                        );
                    });
                }
                if (total_unused > 0) {
                    this->dispatch_paced(n, 1u, [&](uint32_t slice_off, uint32_t slice_cnt) {
                        const auto g_emit1 = this->grid_for_items(slice_cnt, 128);
                        this->record_dispatch(
                            this->pipe_emit_next, this->tbl_emit_next[cb],
                            EmitNextPush { n, active_pairs, this->sh_rest_count, slice_off, slice_cnt, 1u,
                                g_emit1.groups_x },
                            g_emit1.groups
                        );
                    });
                }

                this->cur_buf ^= 1u;
                this->size = next_n;

                if (step >= MAX_REDUCE_STEPS / 2) {
                    utility::logger().info(
                        "block: ", block_id, ", step: ", step, ", required: ", target_count, ", current: ", this->size,
                        '(',
                        utility::fixed(static_cast<double>(this->size) / static_cast<double>(target_count) * 100.0),
                        "%)"
                    );
                }

                ++step;
            }
            this->submit_ring(/*drain=*/true);
        } catch (...) {
            this->drain_quietly();
            throw;
        }
    }

    Splat to_splat(std::shared_ptr<storage::TieredCache> cache) {
        this->submit_ring(/*drain=*/true);
        Splat out(this->size, this->sh_degree, std::move(cache));
        const size_t pages = out.page_count();
        if (pages == 0) {
            return out;
        }

        constexpr size_t SLICE_ROWS = 4096;
        struct UnpackSlice {
            size_t window_idx;
            size_t row_begin;
            size_t row_end;
            size_t batch_row_offset;
        };

        const size_t sh_rest_sz = this->sh_rest_count;
        const uint32_t cb = this->cur_buf;
        const size_t workers = compute_stream_workers(out);
        const size_t step_pages = std::max<size_t>(1, std::min(this->batch_pages, workers));

        try {
            for (size_t p_begin = 0; p_begin < pages; p_begin += step_pages) {
                const size_t p_end = std::min(pages, p_begin + step_pages);
                const size_t window_pages = p_end - p_begin;
                const size_t batch_start = out.page_row_offset(p_begin);
                const size_t batch_end = (p_end == pages) ? out.size() : out.page_row_offset(p_end);
                const size_t batch_rows = batch_end - batch_start;
                if (batch_rows == 0) {
                    continue;
                }
                assert(batch_rows <= this->slot_rows);
                const size_t geom_part = batch_rows * 48;
                const size_t dc_part = batch_rows * 12;
                const size_t rest_part = batch_rows * sh_rest_sz * sizeof(float);

                this->wait_slot(0);
                this->cmds[0].begin();
                this->cmds[0].copy(this->geom[cb], this->readback, geom_part, batch_start * 48, 0);
                this->cmds[0].copy(this->sh_dc[cb], this->readback, dc_part, batch_start * 12, geom_part);
                if (rest_part > 0) {
                    this->cmds[0].copy(
                        this->sh_rest[cb], this->readback, rest_part, batch_start * sh_rest_sz * sizeof(float),
                        geom_part + dc_part
                    );
                }
                this->cmds[0].end();
                this->slot_fence[0] = this->queue.submit(this->cmds[0], this->fence);
                this->slot_units[0] = 0;
                this->wait_slot(0);

                // Invalidate the whole readback allocation once before parallel CPU threads read mapped_data().
                std::byte first {};
                this->readback.read_into(std::span(&first, 1), 0);

                const std::byte* raw = this->readback.mapped_data();
                const float* geom_base = reinterpret_cast<const float*>(raw);
                const float* dc_base = reinterpret_cast<const float*>(raw + geom_part);
                const float* rest_base = reinterpret_cast<const float*>(raw + geom_part + dc_part);

                // 1) Pin write chunks for the window (in parallel across window_pages when > 1).
                std::vector<SplatChunkWriteView> pinned(window_pages);
                if (window_pages > 1) {
                    utility::threading::parallel_chunks(
                        window_pages,
                        1,
                        [&](size_t wb, size_t we) {
                            for (size_t w = wb; w < we; ++w) {
                                pinned[w] =
                                    out.pin_write_chunk(p_begin + w, ColAll, true, storage::PinHint::Streaming);
                            }
                        },
                        window_pages
                    );
                } else {
                    pinned[0] = out.pin_write_chunk(p_begin, ColAll, true, storage::PinHint::Streaming);
                }

                // 2) Flatten (window_idx, 4096-row slice) and unpack across all pool threads.
                std::vector<UnpackSlice> slices;
                slices.reserve(window_pages * ((Splat::PAGE_ROWS + SLICE_ROWS - 1) / SLICE_ROWS));
                for (size_t w = 0; w < window_pages; ++w) {
                    const size_t page = p_begin + w;
                    const size_t page_local_off = out.page_row_offset(page) - batch_start;
                    const size_t count = pinned[w].count();
                    for (size_t rb = 0; rb < count; rb += SLICE_ROWS) {
                        slices.push_back(UnpackSlice { w, rb, std::min(count, rb + SLICE_ROWS), page_local_off + rb });
                    }
                }

                if (!slices.empty()) {
                    utility::threading::parallel_chunks(
                        slices.size(),
                        1,
                        [&](size_t sb, size_t se) {
                            for (size_t s = sb; s < se; ++s) {
                                const auto& sl = slices[s];
                                auto& chunk = pinned[sl.window_idx];
                                const size_t rb = sl.row_begin;
                                const size_t slice_rows = sl.row_end - rb;

                                const float* geom_src = geom_base + sl.batch_row_offset * 12;
                                const float* dc_src = dc_base + sl.batch_row_offset * 3;
                                if (sh_rest_sz > 0) {
                                    const float* rest_src = rest_base + sl.batch_row_offset * sh_rest_sz;
                                    std::memcpy(
                                        chunk.sh_rest().data() + rb * sh_rest_sz,
                                        rest_src,
                                        slice_rows * sh_rest_sz * sizeof(float)
                                    );
                                }

                                auto xs = chunk.x();
                                auto ys = chunk.y();
                                auto zs = chunk.z();
                                auto alphas = chunk.alpha();
                                auto sxs = chunk.scale_x();
                                auto sys = chunk.scale_y();
                                auto szs = chunk.scale_z();
                                auto qxs = chunk.quat_x();
                                auto qys = chunk.quat_y();
                                auto qzs = chunk.quat_z();
                                auto qws = chunk.quat_w();
                                auto rs = chunk.red();
                                auto gs = chunk.green();
                                auto bs = chunk.blue();

                                for (size_t k = 0; k < slice_rows; ++k) {
                                    const size_t i = rb + k;
                                    const float* g = geom_src + k * 12;
                                    xs[i] = g[0];
                                    ys[i] = g[1];
                                    zs[i] = g[2];
                                    alphas[i] = g[3];
                                    sxs[i] = g[4];
                                    sys[i] = g[5];
                                    szs[i] = g[6];
                                    qxs[i] = g[8];
                                    qys[i] = g[9];
                                    qzs[i] = g[10];
                                    qws[i] = g[11];
                                    const float* dc = dc_src + k * 3;
                                    rs[i] = dc[0];
                                    gs[i] = dc[1];
                                    bs[i] = dc[2];
                                }
                            }
                        }
                    );
                }

                // 3) Unpin chunks cleanly before advancing to the next window.
                pinned.clear();
            }
            this->cur_cmd = 0;
        } catch (...) {
            this->drain_quietly();
            throw;
        }
        return out;
    }
};

std::optional<size_t> recommend_gpu_single_lod_max_rows(
    size_t attr_count,
    uint32_t sh_degree,
    const std::shared_ptr<storage::TieredCache>& cache
) noexcept {
    try {
        const gpu::ComputeDevice device;
        const auto& limits = device.limits();
        if (limits.storage_buffer_bindings < 13 || limits.push_constant_bytes < 32 ||
            limits.shared_memory_bytes < 16384 || limits.workgroup_count[0] == 0 ||
            limits.workgroup_count[1] == 0) {
            return std::nullopt;
        }

        const auto mem = device.memory_info();
        const uint64_t sh_rest_count = static_cast<uint64_t>(SH_COUNTS.at(sh_degree));
        const uint64_t single_limit =
            std::min<uint64_t>(static_cast<uint64_t>(limits.storage_buffer_bytes), MAX_SINGLE_BUFFER_BYTES);
        const uint64_t max_single_buf_per_row = std::max<uint64_t>(64ULL, 4ULL * sh_rest_count);
        const uint64_t device_bytes_per_row = 520ULL + 8ULL * sh_rest_count;

        uint64_t max_rows = std::numeric_limits<uint64_t>::max();
        if (single_limit > 0) {
            max_rows = std::min(max_rows, single_limit / max_single_buf_per_row);
        }
        if (mem.available_bytes > 0) {
            max_rows = std::min(max_rows, pct85(static_cast<uint64_t>(mem.available_bytes)) / device_bytes_per_row);
        }

        const bool unlimited = !cache || cache->budget().is_unlimited();
        if (!unlimited) {
            const uint64_t limit = cache->budget().limit_bytes();
            const uint64_t usable = (limit / 4ULL) * 3ULL + ((limit % 4ULL) * 3ULL) / 4ULL;
            if (mem.unified_memory) {
                const uint64_t uma_per_row =
                    device_bytes_per_row + 4ULL * static_cast<uint64_t>(attr_count);
                max_rows = std::min(max_rows, usable / uma_per_row);
            } else {
                const uint64_t host_per_row = std::max<uint64_t>(216ULL, 4ULL * static_cast<uint64_t>(attr_count));
                max_rows = std::min(max_rows, usable / host_per_row);
            }
        }

        return static_cast<size_t>(std::min<uint64_t>(max_rows, std::numeric_limits<size_t>::max()));
    } catch (...) {
        return std::nullopt;
    }
}

GpuLodSession::GpuLodSession(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
GpuLodSession::~GpuLodSession() = default;

std::unique_ptr<GpuLodSession> GpuLodSession::try_create(
    size_t max_rows,
    uint32_t sh_degree,
    const std::shared_ptr<storage::TieredCache>& cache
) noexcept {
    try {
        auto impl = std::make_unique<Impl>(max_rows, sh_degree, cache);
        return std::unique_ptr<GpuLodSession>(new GpuLodSession(std::move(impl)));
    } catch (const std::exception& error) {
        utility::logger().warn("GPU LOD unavailable (", error.what(), "); falling back to CPU.");
        return nullptr;
    } catch (...) {
        utility::logger().warn("GPU LOD unavailable (unknown error); falling back to CPU.");
        return nullptr;
    }
}

size_t GpuLodSession::load_pruned_splat(const Splat& input, bool sanitize_scales) {
    return this->impl_->load_pruned_splat(input, sanitize_scales);
}

size_t GpuLodSession::size() const noexcept { return this->impl_->size; }

void GpuLodSession::reduce_inplace(size_t block_id, size_t target_count, float scale_boost) {
    this->impl_->reduce_inplace(block_id, target_count, scale_boost);
}

Splat GpuLodSession::to_splat(std::shared_ptr<storage::TieredCache> cache) {
    return this->impl_->to_splat(std::move(cache));
}

} // namespace splat_transform::splat
