export module splat_transform.voxel.compute;

import std;
import splat_transform.third_party.eigen;
import splat_transform.utility;
import splat_transform.storage;
import splat_transform.gpu;
import splat_transform.shaders.candidate_count;
import splat_transform.shaders.candidate_scatter;
import splat_transform.shaders.compact;
import splat_transform.shaders.dilate;
import splat_transform.shaders.expand;
import splat_transform.shaders.voxelize;
import splat_transform.voxel.grid;
import splat_transform.voxel.voxelize;
import splat_transform.voxel.gpu_workspace;

namespace splat_transform::voxel {
inline constexpr int32_t BATCH_BLOCKS = Grid::Storage::BLOCK_SIDE;

size_t workspace_retain_limit() noexcept {
    const auto& mem_budget = storage::TieredCache::current()->budget();
    if (mem_budget.is_unlimited()) {
        return 32ULL * 1024 * 1024;
    }
    const uint64_t budget = mem_budget.limit_bytes();
    return static_cast<size_t>(std::min<uint64_t>(32ULL * 1024 * 1024, std::max<uint64_t>(256ULL * 1024, budget / 4)));
}

void maybe_trim(GpuWorkspace& work) {
    const auto& mem_budget = storage::TieredCache::current()->budget();
    if (!mem_budget.is_unlimited() && mem_budget.used_bytes() > (mem_budget.limit_bytes() / 4) * 3) {
        work.trim(workspace_retain_limit());
    }
}

bool can_upload_full_gaussians(
    size_t point_bytes, size_t storage_limit, const gpu::ComputeDevice& device, bool uma
) noexcept {
    if (point_bytes > storage_limit) {
        return false;
    }
    if (point_bytes > device.available_memory() / 2) {
        return false;
    }
    const auto& mem_budget = storage::TieredCache::current()->budget();
    if (mem_budget.is_unlimited()) {
        return true;
    }
    const uint64_t limit = mem_budget.limit_bytes();
    if (uma) {
        return point_bytes <= limit / 2 &&
               point_bytes <= mem_budget.headroom_bytes() + mem_budget.cache_bytes() / 2;
    }
    constexpr uint64_t HOST_STAGING_ROOM = 64ULL << 20;
    return limit >= HOST_STAGING_ROOM &&
           mem_budget.headroom_bytes() + mem_budget.cache_bytes() / 2 >= HOST_STAGING_ROOM;
}

size_t host_gaussian_chunk_limit(size_t device_limit) noexcept {
    const auto& mem_budget = storage::TieredCache::current()->budget();
    const size_t host_cap = mem_budget.is_unlimited()
                                ? static_cast<size_t>(2ULL * 1024 * 1024)
                                : static_cast<size_t>(std::clamp<uint64_t>(
                                      mem_budget.limit_bytes() / (sizeof(Gaussian) * 8), 4096ULL, 2ULL * 1024 * 1024
                                  ));
    return std::max<size_t>(1, std::min(device_limit, host_cap));
}

void merge_unique_u32(std::span<const uint32_t> a, std::span<const uint32_t> b, std::vector<uint32_t>& out) {
    out.clear();
    out.reserve(a.size() + b.size());
    size_t i = 0;
    size_t j = 0;
    auto push = [&](uint32_t value) {
        if (out.empty() || out.back() != value) {
            out.push_back(value);
        }
    };
    while (i < a.size() && j < b.size()) {
        if (a[i] < b[j]) {
            push(a[i++]);
        } else if (b[j] < a[i]) {
            push(b[j++]);
        } else {
            push(a[i]);
            ++i;
            ++j;
        }
    }
    while (i < a.size()) {
        push(a[i++]);
    }
    while (j < b.size()) {
        push(b[j++]);
    }
}

void dedup_sort_u32(std::span<const uint32_t> raw_indices, std::vector<uint32_t>& unique_globals) {
    const size_t n = raw_indices.size();
    if (n == 0) {
        unique_globals.clear();
        return;
    }
    auto& pool = utility::threading::default_pool();
    const size_t max_chunks = std::min<size_t>({ pool.thread_count(), n / 32768, size_t { 16 } });
    if (max_chunks <= 1) {
        unique_globals.assign(raw_indices.begin(), raw_indices.end());
        std::ranges::sort(unique_globals);
        const auto dup = std::ranges::unique(unique_globals);
        unique_globals.erase(dup.begin(), dup.end());
        return;
    }
    std::vector<std::vector<uint32_t>> chunks(max_chunks);
    auto sort_chunk = [&](size_t c) {
        const size_t begin = (n * c) / max_chunks;
        const size_t end = (n * (c + 1)) / max_chunks;
        auto& vec = chunks[c];
        vec.assign(
            raw_indices.begin() + static_cast<ptrdiff_t>(begin), raw_indices.begin() + static_cast<ptrdiff_t>(end)
        );
        std::ranges::sort(vec);
        const auto dup = std::ranges::unique(vec);
        vec.erase(dup.begin(), dup.end());
    };
    {
        utility::threading::TaskGroup<void> tasks(pool, max_chunks - 1);
        for (size_t c = 1; c < max_chunks; ++c) {
            tasks.submit(sort_chunk, c);
        }
        sort_chunk(0);
        for (size_t t = 0; t < tasks.size(); ++t) {
            tasks.get(t);
        }
    }
    while (chunks.size() > 1) {
        const size_t pairs = chunks.size() / 2;
        const bool has_odd = (chunks.size() & 1) != 0;
        std::vector<std::vector<uint32_t>> next(pairs + (has_odd ? 1 : 0));
        auto merge_pair = [&](size_t p) {
            merge_unique_u32(chunks[p * 2], chunks[p * 2 + 1], next[p]);
            std::vector<uint32_t>().swap(chunks[p * 2]);
            std::vector<uint32_t>().swap(chunks[p * 2 + 1]);
        };
        if (pairs > 1) {
            utility::threading::TaskGroup<void> tasks(pool, pairs - 1);
            for (size_t p = 1; p < pairs; ++p) {
                tasks.submit(merge_pair, p);
            }
            merge_pair(0);
            for (size_t t = 0; t < tasks.size(); ++t) {
                tasks.get(t);
            }
        } else {
            merge_pair(0);
        }
        if (has_odd) {
            next[pairs] = std::move(chunks.back());
        }
        chunks = std::move(next);
    }
    unique_globals = std::move(chunks[0]);
}

struct GaussianAccessor {
    std::span<const Gaussian> flat;
    const storage::TieredArray<Gaussian>* paged = nullptr;

    size_t size() const noexcept { return this->paged ? this->paged->size() : this->flat.size(); }
    bool empty() const noexcept { return this->size() == 0; }
    bool is_flat() const noexcept { return this->paged == nullptr; }

    void gather_sorted(std::span<const uint32_t> sorted_indices, std::vector<Gaussian>& out) const {
        const size_t n = sorted_indices.size();
        out.resize(n);
        if (n == 0) {
            return;
        }
        if (this->is_flat()) {
            utility::threading::parallel_chunks(n, 16384, [&](size_t begin, size_t end) {
                for (size_t i = begin; i < end; ++i) {
                    out[i] = this->flat[sorted_indices[i]];
                }
            });
            return;
        }
        const uint32_t shift = this->paged->table().page_shift();
        const uint32_t mask = this->paged->table().page_mask();
        if (n < 4096) {
            size_t cached_page = std::numeric_limits<size_t>::max();
            storage::PartitionReadLease lease;
            std::span<const Gaussian> page_span;
            for (size_t i = 0; i < n; ++i) {
                const size_t idx = sorted_indices[i];
                const size_t page = idx >> shift;
                const size_t local = idx & mask;
                if (page != cached_page) {
                    lease = this->paged->pin_read_page(page, storage::PinHint::Streaming);
                    page_span = lease.tuples<Gaussian>();
                    cached_page = page;
                }
                out[i] = page_span[local];
            }
            return;
        }
        struct PageRun {
            size_t page;
            size_t begin;
            size_t end;
        };
        std::vector<PageRun> runs;
        for (size_t pos = 0; pos < n;) {
            const size_t page = static_cast<size_t>(sorted_indices[pos]) >> shift;
            const uint64_t next_first = (static_cast<uint64_t>(page) + 1ULL) << shift;
            size_t end = n;
            if (next_first <= std::numeric_limits<uint32_t>::max()) {
                const auto tail = sorted_indices.subspan(pos);
                const auto it = std::ranges::lower_bound(tail, static_cast<uint32_t>(next_first));
                end = pos + static_cast<size_t>(it - tail.begin());
            }
            runs.push_back({ page, pos, end });
            pos = end;
        }
        const uint64_t page_bytes = static_cast<uint64_t>(this->paged->page_rows()) * sizeof(Gaussian);
        storage::parallel_pages(runs.size(), page_bytes, [&](size_t r) {
            const auto& run = runs[r];
            auto lease = this->paged->pin_read_page(run.page, storage::PinHint::Streaming);
            const auto page_span = lease.tuples<Gaussian>();
            for (size_t i = run.begin; i < run.end; ++i) {
                out[i] = page_span[sorted_indices[i] & mask];
            }
        });
    }
};

GaussianAccessor make_accessor(const PreparedData& data) noexcept {
    return data.is_paged() ? GaussianAccessor { {}, &data.paged_gaussians }
                           : GaussianAccessor { data.gaussians, nullptr };
}

void upload_gaussians(GpuWorkspace& work, size_t slot, const GaussianAccessor& gaussians) {
    if (gaussians.is_flat()) {
        work.upload_bytes(slot, std::as_bytes(gaussians.flat));
        return;
    }
    const size_t total_bytes = gaussians.size() * sizeof(Gaussian);
    const size_t page_count = gaussians.paged->page_count();
    size_t page = 0;
    size_t page_row_offset = 0;
    work.upload_streamed(slot, total_bytes, [&](std::byte* out, size_t max_bytes) -> size_t {
        const size_t max_rows = max_bytes / sizeof(Gaussian);
        size_t copied_bytes = 0;
        size_t rows_in_chunk = 0;
        while (page < page_count && rows_in_chunk < max_rows) {
            auto lease = gaussians.paged->pin_read_page(page, storage::PinHint::Streaming);
            const auto rows = lease.tuples<Gaussian>();
            const size_t avail = rows.size() - page_row_offset;
            const size_t take = std::min(avail, max_rows - rows_in_chunk);
            if (take > 0) {
                std::memcpy(out + copied_bytes, rows.data() + page_row_offset, take * sizeof(Gaussian));
                copied_bytes += take * sizeof(Gaussian);
                rows_in_chunk += take;
                page_row_offset += take;
            }
            if (page_row_offset >= rows.size()) {
                ++page;
                page_row_offset = 0;
            }
        }
        return copied_bytes;
    });
}

std::vector<uint32_t> voxelize_impl(
    GpuWorkspace& work, const GaussianAccessor& gaussians, std::span<const uint32_t> indices,
    std::span<const VoxelBatch> batches, float resolution, float cutoff, uint32_t max_blocks
) {
    using enum gpu::BufferAccess;
    if (batches.empty()) {
        return {};
    }
    struct Parameters {
        float resolution;
        float cutoff;
        uint32_t max_blocks;
        uint32_t accumulation;
        uint32_t first_block;
    };
    static_assert(sizeof(Parameters) == 20);
    const auto& device = work.device();
    const size_t storage = device.limits().storage_buffer_bytes;
    const size_t point_bytes = gaussians.size() * sizeof(Gaussian);
    const size_t words = batches.size() * static_cast<size_t>(max_blocks) * 2;
    std::vector<uint32_t> output(words);
    const auto execute = [&](std::span<const Gaussian> points, std::span<const uint32_t> local_indices,
                             std::span<const VoxelBatch> local_batches, Parameters parameters,
                             std::span<const std::byte> previous, std::span<uint32_t> result,
                             bool reuse_inputs = false) {
        const uint64_t end_block = static_cast<uint64_t>(parameters.first_block) + parameters.max_blocks;
        const bool padded = std::ranges::any_of(local_batches, [&](const auto& batch) {
            return static_cast<uint64_t>(batch.blocks_x) * batch.blocks_y * batch.blocks_z < end_block;
        });
        work.execute(
            { "voxelize", shaders::voxelize, { Read, Read, Read, ReadWrite }, sizeof(Parameters),
                { { 0, parameters.accumulation || parameters.first_block ? 1u : 0u } } },
            { { std::as_bytes(points), 0, {}, reuse_inputs }, { std::as_bytes(local_indices), 0, {}, reuse_inputs },
                { std::as_bytes(local_batches), 0 },
                { previous, result.size_bytes(), std::as_writable_bytes(result), false, padded } },
            std::as_bytes(std::span(&parameters, 1)),
            { parameters.max_blocks, 1, static_cast<uint32_t>(local_batches.size()) }
        );
    };
    bool full_gpu_upload = can_upload_full_gaussians(point_bytes, storage, device, work.is_uma());
    const auto dispatch_fast = [&](std::span<const VoxelBatch> local_batches, std::span<uint32_t> result,
                                   bool upload_inputs) {
        if (upload_inputs) {
            upload_gaussians(work, 0, gaussians);
            work.upload_bytes(1, std::as_bytes(indices));
        }
        work.upload_bytes(2, std::as_bytes(local_batches));
        const Parameters parameters { resolution, cutoff, max_blocks, 0, 0 };
        const uint64_t end_block = static_cast<uint64_t>(parameters.first_block) + parameters.max_blocks;
        const bool padded = std::ranges::any_of(local_batches, [&](const auto& batch) {
            return static_cast<uint64_t>(batch.blocks_x) * batch.blocks_y * batch.blocks_z < end_block;
        });
        const std::array<StreamSlotBinding, 4> slots {
            StreamSlotBinding { point_bytes, upload_inputs && gaussians.empty() },
            StreamSlotBinding { indices.size_bytes(), upload_inputs && indices.empty() },
            StreamSlotBinding { local_batches.size_bytes(), false },
            StreamSlotBinding { result.size_bytes(), padded }
        };
        work.dispatch(
            { "voxelize", shaders::voxelize, { Read, Read, Read, ReadWrite }, sizeof(Parameters), { { 0, 0u } } },
            slots, std::as_bytes(std::span(&parameters, 1)),
            { parameters.max_blocks, 1, static_cast<uint32_t>(local_batches.size()) }, size_t { 3 },
            std::as_writable_bytes(result)
        );
    };
    if (full_gpu_upload && indices.size_bytes() <= storage && batches.size_bytes() <= storage &&
        words <= storage / 4 && max_blocks <= device.limits().workgroup_count[0] &&
        batches.size() <= device.limits().workgroup_count[2]) {
        try {
            dispatch_fast(batches, output, true);
            maybe_trim(work);
            return output;
        } catch (const gpu::AllocationFailure&) {
            work.trim(0);
            std::ranges::fill(output, 0u);
            full_gpu_upload = false;
        }
    }

    const size_t point_limit = host_gaussian_chunk_limit(storage / sizeof(Gaussian));
    const size_t index_limit = storage / sizeof(uint32_t);
    const size_t batch_limit = std::min(
        { storage / sizeof(VoxelBatch), storage / (static_cast<size_t>(max_blocks) * 8),
            static_cast<size_t>(device.limits().workgroup_count[2]) }
    );
    const size_t block_limit = std::min<size_t>(storage / (64 * 4), device.limits().workgroup_count[0]);
    // When only the dispatch/output needs splitting, keep the original input
    // buffers resident instead of duplicating candidates into packed arrays.
    if (full_gpu_upload && indices.size_bytes() <= storage && batch_limit &&
        max_blocks <= device.limits().workgroup_count[0]) {
        try {
            for (size_t begin = 0; begin < batches.size(); begin += batch_limit) {
                const auto local_batches = batches.subspan(begin, std::min(batch_limit, batches.size() - begin));
                const size_t local_words = local_batches.size() * static_cast<size_t>(max_blocks) * 2;
                dispatch_fast(
                    local_batches,
                    std::span(output).subspan(begin * static_cast<size_t>(max_blocks) * 2, local_words), begin == 0
                );
            }
            maybe_trim(work);
            return output;
        } catch (const gpu::AllocationFailure&) {
            work.trim(0);
            std::ranges::fill(output, 0u);
        }
    }

    std::vector<uint32_t> unique_globals;
    std::vector<Gaussian> packed;
    std::vector<uint32_t> local_indices;
    std::vector<VoxelBatch> local_batches;
    auto compact_and_map = [&](std::span<const uint32_t> raw_indices) {
        dedup_sort_u32(raw_indices, unique_globals);
        gaussians.gather_sorted(unique_globals, packed);
        local_indices.resize(raw_indices.size());
        utility::threading::parallel_chunks(raw_indices.size(), 16384, [&](size_t begin, size_t end) {
            for (size_t i = begin; i < end; ++i) {
                const auto it = std::ranges::lower_bound(unique_globals, raw_indices[i]);
                local_indices[i] = static_cast<uint32_t>(it - unique_globals.begin());
            }
        });
    };
    std::vector<uint32_t> batch_raw_indices;
    for (size_t begin = 0; begin < batches.size();) {
        batch_raw_indices.clear();
        local_batches.clear();
        // Compact and deduplicate only the candidates referenced by this dispatch.
        // Sorting unique global indices reads paged Gaussian geometry monotonically.
        if (max_blocks <= device.limits().workgroup_count[0]) {
            const size_t raw_cap = std::min(point_limit, index_limit);
            for (size_t i = begin; i < batches.size() && local_batches.size() < batch_limit; ++i) {
                const auto& batch = batches[i];
                if (batch.index_count > raw_cap - batch_raw_indices.size()) {
                    break;
                }
                auto local = batch;
                local.index_offset = static_cast<uint32_t>(batch_raw_indices.size());
                const auto slice = indices.subspan(static_cast<size_t>(batch.index_offset), batch.index_count);
                batch_raw_indices.append_range(slice);
                local_batches.push_back(local);
            }
        }
        if (!local_batches.empty()) {
            compact_and_map(batch_raw_indices);
            const size_t local_words = local_batches.size() * static_cast<size_t>(max_blocks) * 2;
            execute(
                packed, local_indices, local_batches, { resolution, cutoff, max_blocks, 0, 0 }, {},
                std::span(output).subspan(begin * static_cast<size_t>(max_blocks) * 2, local_words)
            );
            begin += local_batches.size();
            continue;
        }

        // A single dense batch can also exceed the Gaussian buffer limit.
        // Carry float densities between chunks and threshold only the final
        // chunk, preserving candidate order and the shader's saturation rule.
        const auto& batch = batches[begin];
        const size_t chunk_cap = std::min(point_limit, index_limit);
        for (size_t block = 0; block < max_blocks; block += block_limit) {
            const auto block_count = static_cast<uint32_t>(std::min<size_t>(block_limit, max_blocks - block));
            std::vector<uint32_t> state;
            for (size_t point = 0; point < std::max<size_t>(batch.index_count, 1); point += chunk_cap) {
                const size_t count = std::min<size_t>(chunk_cap, batch.index_count - point);
                const bool last = point + count == batch.index_count;
                const uint32_t accumulation = (point ? 1u : 0u) | (last ? 0u : 2u);
                const auto slice = indices.subspan(static_cast<size_t>(batch.index_offset) + point, count);
                compact_and_map(slice);
                auto local = batch;
                local.index_offset = 0;
                local.index_count = static_cast<uint32_t>(count);
                const size_t stride = accumulation ? 64 : 2;
                state.resize(static_cast<size_t>(block_count) * stride);
                execute(
                    packed, local_indices, std::span(&local, 1),
                    { resolution, cutoff, block_count, accumulation, static_cast<uint32_t>(block) },
                    point ? std::as_bytes(std::span(state)) : std::span<const std::byte> {}, state
                );
                if (last) {
                    for (size_t i = 0; i < block_count; ++i) {
                        std::copy_n(
                            state.data() + i * stride, 2,
                            output.data() + (begin * static_cast<size_t>(max_blocks) + block + i) * 2
                        );
                    }
                }
            }
        }
        ++begin;
    }
    maybe_trim(work);
    return output;
}

CandidateBins candidates_impl(
    GpuWorkspace& work, const GaussianAccessor& gaussians, std::array<float, 3> origin, float batch_size,
    std::array<uint32_t, 3> dimensions
) {
    using enum gpu::BufferAccess;
    const size_t bin_count = static_cast<size_t>(dimensions[0]) * dimensions[1] * dimensions[2];
    CandidateBins output;
    output.counts.resize(bin_count);
    output.offsets.resize(bin_count);
    if (gaussians.empty() || !bin_count) {
        return output;
    }
    struct Parameters {
        std::array<float, 3> origin;
        float size;
        std::array<uint32_t, 3> dimensions;
        uint32_t count;
        uint32_t groups_x;
        uint32_t first_bin;
        uint32_t bin_count;
        uint32_t first_point;
    };
    static_assert(sizeof(Parameters) == 48);
    const auto& device = work.device();
    const size_t storage = device.limits().storage_buffer_bytes;
    const size_t point_bytes = gaussians.size() * sizeof(Gaussian);
    const size_t device_point_limit = std::min(storage / sizeof(Gaussian), device.linear_item_limit(128));
    const size_t point_limit =
        gaussians.is_flat() ? device_point_limit : host_gaussian_chunk_limit(device_point_limit);
    const size_t index_limit = storage / sizeof(uint32_t);
    bool split_full_input = false;
    const bool full_gpu_upload = can_upload_full_gaussians(point_bytes, storage, device, work.is_uma());
    if (full_gpu_upload && gaussians.size() <= device_point_limit && bin_count <= index_limit) {
        try {
            // Preserve the one-dispatch path on devices with a large buffer range.
            // Count and scatter share the same uploaded Gaussian buffer.
            const auto groups = device.linear_groups(gaussians.size(), 128);
            const Parameters parameters { origin, batch_size, dimensions, static_cast<uint32_t>(gaussians.size()),
                groups[0], 0, static_cast<uint32_t>(bin_count), 0 };
            const auto push = std::as_bytes(std::span(&parameters, 1));
            upload_gaussians(work, 0, gaussians);
            const std::array<StreamSlotBinding, 2> count_slots {
                StreamSlotBinding { point_bytes, false }, StreamSlotBinding { bin_count * 4, true }
            };
            work.dispatch(
                { "candidate_count", shaders::candidate_count, { Read, ReadWrite }, sizeof(Parameters) }, count_slots,
                push, groups, size_t { 1 }, std::as_writable_bytes(std::span(output.counts))
            );
            uint64_t total = 0;
            for (size_t i = 0; i < bin_count; ++i) {
                output.offsets[i] = static_cast<uint32_t>(total);
                total += output.counts[i];
                if (total > std::numeric_limits<uint32_t>::max()) {
                    throw std::runtime_error("Voxel candidates exceed 32-bit indexing");
                }
            }
            if (!total) {
                maybe_trim(work);
                return output;
            }
            if (total <= index_limit) {
                auto idx_res = storage::TieredCache::current()->budget().reserve_compute(total * sizeof(uint32_t));
                output.indices.resize(static_cast<size_t>(total));
                work.upload_bytes(1, std::as_bytes(std::span(output.offsets)));
                const std::array<StreamSlotBinding, 4> scatter_slots {
                    StreamSlotBinding { point_bytes, false }, StreamSlotBinding { bin_count * 4, false },
                    StreamSlotBinding { bin_count * 4, true },
                    StreamSlotBinding { static_cast<size_t>(total) * 4, false }
                };
                work.dispatch(
                    { "candidate_scatter", shaders::candidate_scatter, { Read, Read, ReadWrite, ReadWrite },
                        sizeof(Parameters) },
                    scatter_slots, push, groups, size_t { 3 }, std::as_writable_bytes(std::span(output.indices))
                );
                maybe_trim(work);
                return output;
            }
            split_full_input = true;
            std::ranges::fill(output.counts, 0u);
        } catch (const gpu::AllocationFailure&) {
            work.trim(0);
            split_full_input = false;
            std::ranges::fill(output.counts, 0u);
            std::ranges::fill(output.offsets, 0u);
            std::vector<uint32_t>().swap(output.indices);
        }
    }
    struct Range {
        uint32_t bin;
        uint32_t offset;
        uint32_t count;
    };
    struct Part {
        std::vector<Range> ranges;
        std::vector<uint32_t> indices;
    };
    std::vector<Part> parts;
    uint64_t total_indices = 0;
    const auto process_span = [&](this auto&& self, std::span<const Gaussian> points, size_t first_point,
                                  size_t first_bin, size_t bins) -> void {
        const size_t point_count = points.size();
        const auto groups = device.linear_groups(point_count, 128);
        const Parameters parameters { origin, batch_size, dimensions, static_cast<uint32_t>(point_count), groups[0],
            static_cast<uint32_t>(first_bin), static_cast<uint32_t>(bins), static_cast<uint32_t>(first_point) };
        const uint32_t windowed = first_bin || bins != bin_count ? 1 : 0;
        const auto push = std::as_bytes(std::span(&parameters, 1));
        std::vector<uint32_t> counts(bins);
        work.execute(
            { "candidate_count", shaders::candidate_count, { Read, ReadWrite }, sizeof(Parameters),
                { { 0, windowed } } },
            { { std::as_bytes(points), 0 }, { {}, bins * 4, std::as_writable_bytes(std::span(counts)) } }, push, groups
        );
        const uint64_t total = std::ranges::fold_left(counts, uint64_t { 0 }, std::plus<> {});
        if (!total) {
            return;
        }
        if (total > index_limit) {
            // Overlap can make scatter output larger than either input. Split
            // again using the measured count, including the one-point case.
            std::vector<uint32_t>().swap(counts);
            if (point_count > 1) {
                const size_t half = point_count / 2;
                self(points.first(half), first_point, first_bin, bins);
                self(points.subspan(half), first_point + half, first_bin, bins);
            } else {
                const size_t half = bins / 2;
                self(points, first_point, first_bin, half);
                self(points, first_point, first_bin + half, bins - half);
            }
            return;
        }
        total_indices += total;
        if (total_indices > std::numeric_limits<uint32_t>::max()) {
            throw std::runtime_error("Voxel candidates exceed 32-bit indexing");
        }
        Part part;
        uint32_t offset = 0;
        for (size_t i = 0; i < bins; ++i) {
            const auto count = counts[i];
            counts[i] = offset;
            if (count) {
                part.ranges.push_back({ static_cast<uint32_t>(first_bin + i), offset, count });
                output.counts[first_bin + i] += count;
                offset += count;
            }
        }
        part.indices.resize(static_cast<size_t>(total));
        work.execute(
            { "candidate_scatter", shaders::candidate_scatter, { Read, Read, ReadWrite, ReadWrite }, sizeof(Parameters),
                { { 0, windowed | (first_point ? 2u : 0u) } } },
            { { std::as_bytes(points), 0, {}, true }, { std::as_bytes(std::span(counts)), 0 }, { {}, bins * 4 },
                { {}, static_cast<size_t>(total) * 4, std::as_writable_bytes(std::span(part.indices)), false, false } },
            push, groups
        );
        parts.push_back(std::move(part));
    };

    if (split_full_input && gaussians.is_flat()) {
        const size_t half = gaussians.flat.size() / 2;
        process_span(gaussians.flat.first(half), 0, 0, bin_count);
        process_span(gaussians.flat.subspan(half), half, 0, bin_count);
    } else if (gaussians.is_flat()) {
        for (size_t bin = 0; bin < bin_count; bin += index_limit) {
            const size_t bins = std::min(index_limit, bin_count - bin);
            for (size_t point = 0; point < gaussians.flat.size(); point += point_limit) {
                const size_t count = std::min(point_limit, gaussians.flat.size() - point);
                process_span(gaussians.flat.subspan(point, count), point, bin, bins);
            }
        }
    } else {
        const size_t page_rows = gaussians.paged->page_rows();
        const size_t pages = gaussians.paged->page_count();
        const size_t pages_per_chunk = std::max<size_t>(1, point_limit / page_rows);
        std::vector<Gaussian> staging;
        for (size_t bin = 0; bin < bin_count; bin += index_limit) {
            const size_t bins = std::min(index_limit, bin_count - bin);
            for (size_t first_page = 0; first_page < pages; first_page += pages_per_chunk) {
                const size_t last_page = std::min(pages, first_page + pages_per_chunk);
                if (last_page - first_page == 1) {
                    auto lease = gaussians.paged->pin_read_page(first_page, storage::PinHint::Streaming);
                    process_span(lease.tuples<Gaussian>(), first_page * page_rows, bin, bins);
                    continue;
                }
                const size_t chunk_pages = last_page - first_page;
                const size_t chunk_rows =
                    std::min(gaussians.size() - first_page * page_rows, chunk_pages * page_rows);
                staging.resize(chunk_rows);
                const uint64_t page_bytes = static_cast<uint64_t>(page_rows) * sizeof(Gaussian);
                storage::parallel_pages(chunk_pages, page_bytes, [&](size_t offset) {
                    auto lease = gaussians.paged->pin_read_page(first_page + offset, storage::PinHint::Streaming);
                    const auto rows = lease.tuples<Gaussian>();
                    std::memcpy(staging.data() + offset * page_rows, rows.data(), rows.size_bytes());
                });
                process_span(staging, first_page * page_rows, bin, bins);
            }
        }
        std::vector<Gaussian>().swap(staging);
    }
    uint32_t offset = 0;
    for (size_t i = 0; i < output.counts.size(); ++i) {
        output.offsets[i] = offset;
        offset += output.counts[i];
    }
    if (parts.size() == 1) {
        output.indices = std::move(parts.front().indices);
    } else {
        auto merge_res = storage::TieredCache::current()->budget().reserve_compute(total_indices * sizeof(uint32_t));
        output.indices.resize(static_cast<size_t>(total_indices));
        for (auto& part : parts) {
            for (const auto& range : part.ranges) {
                std::copy_n(
                    part.indices.data() + range.offset, range.count, output.indices.data() + output.offsets[range.bin]
                );
                output.offsets[range.bin] += range.count;
            }
            std::vector<uint32_t>().swap(part.indices);
        }
        for (size_t i = 0; i < bin_count; ++i) {
            output.offsets[i] -= output.counts[i];
        }
    }
    maybe_trim(work);
    return output;
}

std::vector<uint32_t> execute_dilate_tile(
    GpuWorkspace& work, std::span<const uint32_t> packed, std::array<uint32_t, 3> size, std::array<uint32_t, 3> radii
) {
    using enum gpu::BufferAccess;
    const auto& device = work.device();
    const uint64_t voxels = static_cast<uint64_t>(size[0]) * size[1] * size[2];
    if (voxels > std::numeric_limits<uint32_t>::max()) {
        throw std::runtime_error("GPU dilation tile exceeds 32-bit indexing");
    }
    const size_t count = static_cast<size_t>(voxels / 64);
    const size_t bytes = count * 8;
    const auto expand_groups = device.linear_groups(packed.size() / 3, 128);
    const auto compact_groups = device.linear_groups(count, 128);
    const auto dilate_groups = device.linear_groups(bytes / 4, 128);
    std::array<uint32_t, 5> expand { size[0], size[1], size[2], static_cast<uint32_t>(packed.size() / 3),
        expand_groups[0] };
    std::array<uint32_t, 5> compact { size[0], size[1], size[2], static_cast<uint32_t>(count), compact_groups[0] };
    std::array<std::array<uint32_t, 7>, 3> dilation;
    std::vector<ComputeStage> stages;
    stages.push_back(
        { { "expand", shaders::expand, { Read, ReadWrite }, sizeof(expand) }, { 0, 1 }, std::as_bytes(std::span(expand)),
            expand_groups }
    );
    uint32_t current = 1, next = 2;
    for (size_t axis = 0; axis < 3; ++axis) {
        if (radii[axis]) {
            dilation[axis] = { size[0], size[1], size[2], 0, 0, 0, dilate_groups[0] };
            dilation[axis][3 + axis] = std::min(radii[axis], size[axis] - 1);
            stages.push_back(
                { { "dilate", shaders::dilate, { Read, ReadWrite }, sizeof(dilation[axis]) }, { current, next },
                    std::as_bytes(std::span(dilation[axis])), dilate_groups }
            );
            std::swap(current, next);
        }
    }
    stages.push_back(
        { { "compact", shaders::compact, { Read, ReadWrite }, sizeof(compact) }, { current, 3 },
            std::as_bytes(std::span(compact)), compact_groups }
    );
    std::vector<uint32_t> output(count * 2);
    work.execute_chain(
        { { std::as_bytes(packed), 0 }, { {}, bytes }, { {}, bytes, {}, false, false },
            { {}, count * 8, std::as_writable_bytes(std::span(output)), false, false } },
        stages
    );
    return output;
}

// Reuse GPU/transfer buffers throughout one voxel task (trimming multi-MiB temporary
// slots between operations). Destruction releases its buffers and pipeline cache.
// The enclosing DeviceGuard owns the device context and must outlive this session.
export class VoxelSession {
public:
    VoxelSession() = default;
    ~VoxelSession() noexcept = default;
    VoxelSession(const VoxelSession&) = delete;
    VoxelSession& operator=(const VoxelSession&) = delete;

    CandidateBins candidates(
        std::span<const Gaussian> gaussians, std::array<float, 3> origin, float batch_size,
        std::array<uint32_t, 3> dimensions
    ) {
        return candidates_impl(this->work_, { gaussians, nullptr }, origin, batch_size, dimensions);
    }

    CandidateBins candidates(
        const PreparedData& data, std::array<float, 3> origin, float batch_size, std::array<uint32_t, 3> dimensions
    ) {
        return candidates_impl(this->work_, make_accessor(data), origin, batch_size, dimensions);
    }

    std::vector<uint32_t> voxelize(
        std::span<const Gaussian> gaussians, std::span<const uint32_t> indices, std::span<const VoxelBatch> batches,
        float resolution, float cutoff, uint32_t max_blocks
    ) {
        return voxelize_impl(
            this->work_, { gaussians, nullptr }, indices, batches, resolution, cutoff, max_blocks
        );
    }

    std::vector<uint32_t> voxelize(
        const PreparedData& data, std::span<const uint32_t> indices, std::span<const VoxelBatch> batches,
        float resolution, float cutoff, uint32_t max_blocks
    ) {
        return voxelize_impl(this->work_, make_accessor(data), indices, batches, resolution, cutoff, max_blocks);
    }

    std::vector<uint32_t> dilate_blocks(
        std::span<const uint32_t> blocks, std::array<uint32_t, 3> dimensions, std::array<uint32_t, 3> radii
    ) {
        if (std::ranges::any_of(dimensions, [](uint32_t size) { return !size || size % 4; }) || blocks.size() % 3) {
            throw std::runtime_error("Invalid GPU dilation grid or packed blocks");
        }
        const uint64_t grid_blocks =
            static_cast<uint64_t>(dimensions[0] / 4) * (dimensions[1] / 4) * (dimensions[2] / 4);
        if (grid_blocks > 0x7fffffffULL) {
            throw std::runtime_error("GPU dilation grid exceeds the 31-bit block limit");
        }
        for (size_t axis = 0; axis < 3; ++axis) {
            radii[axis] = std::min(radii[axis], dimensions[axis] - 1);
        }
        auto& work = this->work_;
        const auto& device = work.device();
        const uint64_t plane = static_cast<uint64_t>(dimensions[0]) * dimensions[1];
        const bool fits_32bit_voxels = plane <= std::numeric_limits<uint32_t>::max() / dimensions[2];
        if (fits_32bit_voxels) {
            const uint64_t cells = plane * dimensions[2];
            const size_t dense_bytes = static_cast<size_t>((cells + 31) / 32) * 4;
            if (blocks.size_bytes() <= device.limits().storage_buffer_bytes &&
                dense_bytes <= device.limits().storage_buffer_bytes &&
                blocks.size() / 3 <= device.linear_item_limit(128) &&
                dense_bytes / 4 <= device.linear_item_limit(128)) {
                auto result = execute_dilate_tile(work, blocks, dimensions, radii);
                maybe_trim(work);
                return result;
            }
        }

        Grid sparse_input(
            { static_cast<int32_t>(dimensions[0]), static_cast<int32_t>(dimensions[1]),
                static_cast<int32_t>(dimensions[2]) }
        );
        for (size_t i = 0; i < blocks.size(); i += 3) {
            const uint64_t mask =
                static_cast<uint64_t>(blocks[i + 1]) | (static_cast<uint64_t>(blocks[i + 2]) << 32);
            if (mask) {
                sparse_input.or_mask(sparse_input.block_point(blocks[i]), mask);
            }
        }
        const Grid dilated = this->dilate_grid(
            sparse_input,
            { static_cast<int32_t>(radii[0]), static_cast<int32_t>(radii[1]), static_cast<int32_t>(radii[2]) }
        );
        std::vector<uint32_t> output(static_cast<size_t>(grid_blocks) * 2);
        dilated.masks.for_each_block(0, [&](Eigen::Vector3i p, uint64_t bits) {
            const size_t index = dilated.block_index(p);
            output[index * 2] = static_cast<uint32_t>(bits);
            output[index * 2 + 1] = static_cast<uint32_t>(bits >> 32);
        });
        return output;
    }

    Grid dilate_grid(const Grid& grid, Eigen::Vector3i radius) {
        std::array<uint32_t, 3> radii {};
        for (size_t axis = 0; axis < 3; ++axis) {
            const uint32_t requested = radius[axis] > 0 ? static_cast<uint32_t>(radius[axis]) : 0u;
            radii[axis] = std::min(requested, static_cast<uint32_t>(grid.size[axis] - 1));
        }
        if (!radii[0] && !radii[1] && !radii[2]) {
            return grid;
        }
        const auto extent = grid.extent(false);
        if (!extent) {
            return Grid(grid.size);
        }
        std::array<uint32_t, 3> grid_blocks {
            static_cast<uint32_t>(grid.blocks[0]), static_cast<uint32_t>(grid.blocks[1]),
            static_cast<uint32_t>(grid.blocks[2])
        };
        std::array<uint32_t, 3> minimum, maximum, halo, tile;
        for (size_t axis = 0; axis < 3; ++axis) {
            halo[axis] = (radii[axis] + 3) / 4;
            const uint32_t lo = static_cast<uint32_t>((*extent)[0][axis]);
            const uint32_t hi = static_cast<uint32_t>((*extent)[1][axis]) + 1;
            minimum[axis] = lo - std::min(lo, halo[axis]);
            maximum[axis] = std::min(grid_blocks[axis], hi + halo[axis]);
            tile[axis] = maximum[axis] - minimum[axis];
        }

        auto& work = this->work_;
        const auto& device = work.device();
        // Enforce 32-bit voxel indexing (padded_blocks * 64 <= UINT32_MAX) per tile instead of on the full scene grid.
        const size_t hard_tile_limit = std::min(
            { device.limits().storage_buffer_bytes / 12, device.linear_item_limit(128) / 2,
                static_cast<size_t>(std::numeric_limits<uint32_t>::max() / 64) }
        );
        const auto& mem_budget = storage::TieredCache::current()->budget();
        const size_t host_tile_bytes =
            mem_budget.is_unlimited()
                ? static_cast<size_t>(64ULL * 1024 * 1024)
                : static_cast<size_t>(std::clamp<uint64_t>(
                      mem_budget.limit_bytes() / 16, 4ULL * 1024 * 1024, 64ULL * 1024 * 1024
                  ));
        const size_t soft_tile_limit = std::max<size_t>(1, std::min(hard_tile_limit, host_tile_bytes / 12));
        const auto padded_count = [&] {
            uint64_t count = 1;
            for (size_t axis = 0; axis < 3; ++axis) {
                const uint64_t padded =
                    std::min<uint64_t>(grid_blocks[axis], static_cast<uint64_t>(tile[axis]) + 2ULL * halo[axis]);
                if (padded > std::numeric_limits<uint64_t>::max() / count) {
                    return std::numeric_limits<uint64_t>::max();
                }
                count *= padded;
            }
            return count;
        };
        while (padded_count() > soft_tile_limit) {
            const auto largest = std::ranges::max_element(tile);
            if (*largest <= 1) {
                break;
            }
            *largest = (*largest + 1) / 2;
        }
        if (padded_count() > hard_tile_limit) {
            throw std::runtime_error("GPU storage limit cannot hold the dilation neighborhood");
        }

        Grid output(grid.size);
        std::vector<uint32_t> packed;
        constexpr uint32_t BRICK_BLOCKS = static_cast<uint32_t>(Grid::Storage::BLOCK_SIDE);
        for (uint32_t z = minimum[2]; z < maximum[2]; z += tile[2]) {
            for (uint32_t y = minimum[1]; y < maximum[1]; y += tile[1]) {
                for (uint32_t x = minimum[0]; x < maximum[0]; x += tile[0]) {
                    const std::array<uint32_t, 3> begin { x, y, z };
                    std::array<uint32_t, 3> end, low, high, size;
                    for (size_t axis = 0; axis < 3; ++axis) {
                        end[axis] = std::min(maximum[axis], begin[axis] + tile[axis]);
                        low[axis] = begin[axis] - std::min(begin[axis], halo[axis]);
                        high[axis] = std::min(grid_blocks[axis], end[axis] + halo[axis]);
                        size[axis] = high[axis] - low[axis];
                    }
                    packed.clear();
                    for (uint32_t bz = low[2] / BRICK_BLOCKS; bz <= (high[2] - 1) / BRICK_BLOCKS; ++bz) {
                        const uint32_t z0 = std::max(low[2], bz * BRICK_BLOCKS);
                        const uint32_t z1 = std::min(high[2], (bz + 1) * BRICK_BLOCKS);
                        for (uint32_t by = low[1] / BRICK_BLOCKS; by <= (high[1] - 1) / BRICK_BLOCKS; ++by) {
                            const uint32_t y0 = std::max(low[1], by * BRICK_BLOCKS);
                            const uint32_t y1 = std::min(high[1], (by + 1) * BRICK_BLOCKS);
                            for (uint32_t bx = low[0] / BRICK_BLOCKS; bx <= (high[0] - 1) / BRICK_BLOCKS; ++bx) {
                                const uint32_t x0 = std::max(low[0], bx * BRICK_BLOCKS);
                                if (grid.masks.is_brick_zero(
                                        { static_cast<int32_t>(x0), static_cast<int32_t>(y0),
                                            static_cast<int32_t>(z0) }
                                    )) {
                                    continue;
                                }
                                const uint32_t x1 = std::min(high[0], (bx + 1) * BRICK_BLOCKS);
                                for (uint32_t iz = z0; iz < z1; ++iz) {
                                    for (uint32_t iy = y0; iy < y1; ++iy) {
                                        for (uint32_t ix = x0; ix < x1; ++ix) {
                                            const uint64_t bits = grid.masks.get(
                                                { static_cast<int32_t>(ix), static_cast<int32_t>(iy),
                                                    static_cast<int32_t>(iz) }
                                            );
                                            if (bits) {
                                                const uint32_t local = (ix - low[0]) + (iy - low[1]) * size[0] +
                                                                       (iz - low[2]) * size[0] * size[1];
                                                packed.append_range(
                                                    std::array { local, static_cast<uint32_t>(bits),
                                                        static_cast<uint32_t>(bits >> 32) }
                                                );
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                    if (packed.empty()) {
                        continue;
                    }
                    const auto masks =
                        execute_dilate_tile(work, packed, { size[0] * 4, size[1] * 4, size[2] * 4 }, radii);
                    for (uint32_t iz = begin[2]; iz < end[2]; ++iz) {
                        for (uint32_t iy = begin[1]; iy < end[1]; ++iy) {
                            const size_t local_row = static_cast<size_t>(begin[0] - low[0]) +
                                                     static_cast<size_t>(iy - low[1]) * size[0] +
                                                     static_cast<size_t>(iz - low[2]) * size[0] * size[1];
                            for (uint32_t ix = begin[0]; ix < end[0]; ++ix) {
                                const size_t local = local_row + (ix - begin[0]);
                                const uint64_t bits = static_cast<uint64_t>(masks[local * 2]) |
                                                      (static_cast<uint64_t>(masks[local * 2 + 1]) << 32);
                                if (bits) {
                                    output.masks.set(
                                        { static_cast<int32_t>(ix), static_cast<int32_t>(iy),
                                            static_cast<int32_t>(iz) },
                                        bits
                                    );
                                }
                            }
                        }
                    }
                }
            }
        }
        maybe_trim(work);
        return output;
    }

private:
    GpuWorkspace work_;
};

struct Batch {
    Eigen::Vector3i origin;
    Eigen::Vector3i dimensions;
    uint32_t offset;
    uint32_t count;
};

struct Batches {
    std::vector<Batch> batches;
    std::vector<uint32_t> indices;
};

void sort_candidates(CandidateBins& candidates) {
    const auto sort = [&](size_t begin, size_t end) {
        for (size_t key = begin; key < end; ++key) {
            const auto count = candidates.counts[key];
            if (count > 1) {
                std::ranges::sort(std::span(candidates.indices).subspan(candidates.offsets[key], count));
            }
        }
    };
    const size_t bins = candidates.counts.size();
    const size_t grain = bins < 4096 ? 1 : 32;
    if (bins <= grain || candidates.indices.size() < 4096) {
        sort(0, bins);
        return;
    }
    utility::threading::parallel_chunks(bins, grain, sort);
}

Batches build_batches(
    VoxelSession& session, const PreparedData& data, const Grid& grid, const Eigen::AlignedBox3f& bounds,
    float resolution
) {
    Eigen::Vector3i count;
    for (int32_t a = 0; a < 3; ++a) {
        count[a] = (grid.blocks[a] + BATCH_BLOCKS - 1) / BATCH_BLOCKS;
    }
    const float batch_size = Grid::Storage::VOXEL_SIDE * resolution;
    const std::array<float, 3> origin { static_cast<float>(bounds.min()[0]), static_cast<float>(bounds.min()[1]),
        static_cast<float>(bounds.min()[2]) };
    const std::array<uint32_t, 3> dims { static_cast<uint32_t>(count[0]), static_cast<uint32_t>(count[1]),
        static_cast<uint32_t>(count[2]) };
    auto candidates_time = utility::logger().time("Voxel GPU candidates");
    auto candidates = session.candidates(data, origin, batch_size, dims);
    candidates_time.finish();
    auto sort_time = utility::logger().time("Voxel GPU candidate sorting");
    // Each bin owns a disjoint range. Parallel sorting preserves the exact
    // ascending accumulation order without serializing all scene candidates.
    sort_candidates(candidates);
    std::vector<Batch> output;
    output.reserve(std::ranges::count_if(candidates.counts, [](auto size) { return size != 0; }));
    for (size_t key = 0; key < candidates.counts.size(); ++key) {
        if (!candidates.counts[key]) {
            continue;
        }
        Eigen::Vector3i batch_origin { static_cast<int32_t>(key % count[0]) * BATCH_BLOCKS,
            static_cast<int32_t>(key / count[0] % count[1]) * BATCH_BLOCKS,
            static_cast<int32_t>(key / (static_cast<uint64_t>(count[0]) * count[1])) * BATCH_BLOCKS };
        Eigen::Vector3i dimensions;
        for (int32_t a = 0; a < 3; ++a) {
            dimensions[a] = std::min(BATCH_BLOCKS, grid.blocks[a] - batch_origin[a]);
        }
        output.push_back({ batch_origin, dimensions, candidates.offsets[key], candidates.counts[key] });
    }
    return { std::move(output), std::move(candidates.indices) };
}

class GpuBackend final : public Backend {
public:
    std::string_view name() const noexcept override { return "GPU"; }
    bool requires_gpu() const noexcept override { return true; }
    Grid voxelize(
        const PreparedData& data, const Eigen::AlignedBox3f& bounds, float resolution, float cutoff
    ) const override {
        auto output = make_grid(bounds, resolution);
        const auto [batches, indices] = build_batches(this->session_, data, output, bounds, resolution);
        std::vector<VoxelBatch> specs;
        specs.reserve(batches.size());
        for (const auto& b : batches) {
            specs.push_back(
                { b.offset, b.count, static_cast<uint32_t>(b.dimensions[0]), static_cast<uint32_t>(b.dimensions[1]),
                    static_cast<uint32_t>(b.dimensions[2]),
                    static_cast<float>(bounds.min()[0] + b.origin[0] * 4 * resolution),
                    static_cast<float>(bounds.min()[1] + b.origin[1] * 4 * resolution),
                    static_cast<float>(bounds.min()[2] + b.origin[2] * 4 * resolution) }
            );
        }
        auto dispatch_time = utility::logger().time("Voxel GPU dispatch");
        const auto masks =
            this->session_.voxelize(data, indices, specs, resolution, cutoff, Grid::Storage::BLOCK_CAPACITY);
        dispatch_time.finish();
        output.masks.assign_bricks(
            batches.size(), [&](size_t i) { return output.masks.brick_index(batches[i].origin); },
            [&](size_t i) {
                Grid::Storage::Masks brick {};
                const auto& dims = batches[i].dimensions;
                const uint32_t* words = masks.data() + i * Grid::Storage::BLOCK_CAPACITY * 2;
                if constexpr (std::endian::native == std::endian::little) {
                    if ((dims.array() == BATCH_BLOCKS).all()) {
                        std::memcpy(brick.data(), words, sizeof(brick));
                        return brick;
                    }
                }
                for (int32_t z = 0; z < dims.z(); ++z) {
                    for (int32_t y = 0; y < dims.y(); ++y) {
                        for (int32_t x = 0; x < dims.x(); ++x) {
                            brick[x + BATCH_BLOCKS * (y + BATCH_BLOCKS * z)] =
                                static_cast<uint64_t>(words[0]) | (static_cast<uint64_t>(words[1]) << 32);
                            words += 2;
                        }
                    }
                }
                return brick;
            }
        );
        return output;
    }
    Grid dilate(const Grid& grid, Eigen::Vector3i radius) const override {
        return this->session_.dilate_grid(grid, radius);
    }

private:
    mutable VoxelSession session_;
};

export std::unique_ptr<Backend> gpu_backend() { return std::make_unique<GpuBackend>(); }
} // namespace splat_transform::voxel
