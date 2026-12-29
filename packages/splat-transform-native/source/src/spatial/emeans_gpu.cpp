#include "emeans_gpu.h"
#include "cluster_gpu.h"
#include <shaders/emeans_assign.h>
#include <shaders/emeans_bin.h>
#include <shaders/emeans_offsets.h>
#include <shaders/emeans_reduce.h>
#include <shaders/emeans_split.h>
#include <shaders/emeans_update.h>
#include <storage/tiered_cache.h>
#include <utility/logger.h>
#include <algorithm>
#include <bit>
#include <limits>
#include <utility>

namespace splat_transform::spatial {
namespace {
using enum gpu::BufferAccess;
using enum gpu::BufferMemory;
using Centers = decltype(Clustering::centroids);
enum Update : uint32_t {
    Initialize,
    Train,
    LastEpoch,
    Finish
};

template<typename... Buffers>
gpu::DescriptorTable table(
    const gpu::ComputeDevice& device, const gpu::ComputePipeline& pipeline, const Buffers&... buffers
) {
    return device.create_descriptor_table(pipeline, std::array { gpu::BufferRange { &buffers }... });
}

template<size_t Size>
void dispatch(
    gpu::CommandList& commands, const gpu::ComputePipeline& pipeline, const gpu::DescriptorTable& bindings,
    std::array<uint32_t, 3> groups, const std::array<uint32_t, Size>& parameters
) {
    commands.bind_pipeline(pipeline);
    commands.bind_descriptor_table(bindings);
    commands.push_constants(std::as_bytes(std::span(parameters)));
    commands.dispatch(groups);
}
} // namespace

EmeansWorkspace EmeansWorkspace::plan(size_t rows, size_t columns, size_t capacity, size_t max_chunk_rows, ClusterLimits limits) {
    const size_t stride = (columns + 3) / 4 * 4;
    const size_t row_bytes = (stride + 1) * sizeof(float);
    const size_t chunk_rows =
        std::min({ rows, max_chunk_rows, limits.storage_buffer_bytes / row_bytes, limits.workgroups * 128 });
    if (!chunk_rows || capacity > limits.storage_buffer_bytes / row_bytes) {
        throw gpu::AllocationFailure("e-means point row or centroid table exceeds the storage buffer limit");
    }
    EmeansWorkspace work {};
    work.capacity = capacity;
    work.stride = stride;
    work.center_bytes = capacity * stride * sizeof(float);
    work.state_bytes = 2 * capacity * sizeof(float);
    work.sum_bytes = capacity * row_bytes;
    work.bin_bytes = (2 * capacity + 1) * sizeof(uint32_t);
    work.pair_bytes = std::max<size_t>(1, capacity / 2) * sizeof(EmeansGpu::Split);
    const size_t fixed = work.center_bytes + work.state_bytes + 2 * work.sum_bytes + work.bin_bytes + work.pair_bytes;
    const size_t bytes_per_point = row_bytes + sizeof(uint32_t); // Padded SH, weight and label.
    if (rows > (std::numeric_limits<size_t>::max() - fixed - sizeof(uint32_t)) / bytes_per_point) {
        throw gpu::AllocationFailure("e-means device workspace size overflows");
    }
    const size_t resident = fixed + rows * bytes_per_point;
    const size_t minimum = resident + sizeof(uint32_t);
    if (minimum > limits.memory_bytes) {
        throw gpu::AllocationFailure(
            "e-means needs at least " + utility::format_size(minimum) + " of device memory, " +
            utility::format_size(limits.memory_bytes) + " available (short by " +
            utility::format_size(minimum - limits.memory_bytes) + ")"
        );
    }
    work.chunk_rows = std::min(chunk_rows, (limits.memory_bytes - resident) / sizeof(uint32_t));
    work.member_bytes = work.chunk_rows * sizeof(uint32_t);
    work.device_bytes = resident + work.member_bytes;
    return work;
}

EmeansWorkspace EmeansWorkspace::for_device(FeatureView points, size_t capacity, size_t max_chunk_rows) {
    const gpu::ComputeDevice device;
    const auto limits = device.limits();
    const bool uma = is_unified_memory_gpu(device.info());
    const auto& mem_budget = storage::TieredCache::current()->budget();
    size_t budget = device.available_memory();
    if (uma && !mem_budget.is_unlimited()) {
        const uint64_t host_cap = mem_budget.limit_bytes() / 2;
        budget = static_cast<size_t>(std::min<uint64_t>(budget, host_cap));
    }
    const uint64_t rows = static_cast<uint64_t>(points.rows());
    const uint64_t host_vectors_bytes =
        rows <= std::numeric_limits<uint64_t>::max() / 12ULL ? rows * 12ULL : std::numeric_limits<uint64_t>::max();
    if (!mem_budget.is_unlimited() && host_vectors_bytes > mem_budget.limit_bytes()) {
        throw gpu::AllocationFailure(
            "e-means host working set exceeds memory budget (" +
            utility::format_size(
                static_cast<size_t>(std::min<uint64_t>(host_vectors_bytes, std::numeric_limits<size_t>::max()))
            ) +
            " > " +
            utility::format_size(
                static_cast<size_t>(std::min<uint64_t>(mem_budget.limit_bytes(), std::numeric_limits<size_t>::max()))
            ) +
            ")"
        );
    }
    auto work = plan(points.rows(), points.dimensions(), capacity, max_chunk_rows, { limits.storage_buffer_bytes, limits.workgroup_count[0], budget });
    if (!mem_budget.is_unlimited()) {
        const uint64_t row_bytes = static_cast<uint64_t>(work.stride + 1) * sizeof(float);
        const uint64_t min_readback = std::max<uint64_t>(work.center_bytes, work.member_bytes);
        const uint64_t staging_bytes = static_cast<uint64_t>(work.chunk_rows) * row_bytes;
        const uint64_t min_host_staging =
            static_cast<uint64_t>(work.center_bytes) + min_readback + staging_bytes +
            (uma ? static_cast<uint64_t>(work.device_bytes) : 0ULL);
        if (min_host_staging > mem_budget.limit_bytes() - host_vectors_bytes) {
            const uint64_t needed =
                host_vectors_bytes <= std::numeric_limits<uint64_t>::max() - min_host_staging
                    ? host_vectors_bytes + min_host_staging
                    : std::numeric_limits<uint64_t>::max();
            throw gpu::AllocationFailure(
                "e-means host working set exceeds memory budget (" +
                utility::format_size(static_cast<size_t>(std::min<uint64_t>(needed, std::numeric_limits<size_t>::max()))) +
                " > " +
                utility::format_size(static_cast<size_t>(
                    std::min<uint64_t>(mem_budget.limit_bytes(), std::numeric_limits<size_t>::max())
                )) +
                ")"
            );
        }
    }
    utility::logger().info(
        "SOG SH e-means workspace: ", utility::format_size(work.device_bytes), ", ", utility::format_size(budget),
        " available, ", work.chunk_rows, " rows per chunk"
    );
    return work;
}

void EmeansDispatchSize::reset(uint32_t entries, size_t stride, size_t chunk_rows) {
    // Start conservatively before throughput is known; once calibrated, scale up to four chunks by measured duration.
    constexpr uint64_t COLD_SH_TERMS = uint64_t { 1 } << 34;
    constexpr double TARGET_MS = 48.0;
    const uint64_t terms = static_cast<uint64_t>(entries) * stride;
    const auto chunk = std::min(chunk_rows, EmeansWorkspace::DEFAULT_CHUNK_ROWS);
    const auto limit = std::max<uint64_t>(GROUP_ROWS, 4 * chunk);
    this->max_rows_ = static_cast<uint32_t>(limit / GROUP_ROWS * GROUP_ROWS);
    uint64_t predicted = std::min<uint64_t>(chunk, COLD_SH_TERMS / terms);
    if (this->terms_per_ms_ > 0) {
        const double raw = TARGET_MS * this->terms_per_ms_ / static_cast<double>(terms);
        predicted = raw >= this->max_rows_ ? this->max_rows_ : static_cast<uint64_t>(std::max(0.0, raw));
    }
    this->rows_ =
        static_cast<uint32_t>(std::clamp<uint64_t>(predicted, GROUP_ROWS, this->max_rows_) / GROUP_ROWS * GROUP_ROWS);
    this->terms_per_row_ = terms;
    this->trend_ = 0;
}

void EmeansDispatchSize::observe(
    uint32_t submitted_rows, std::chrono::steady_clock::duration latency, std::chrono::steady_clock::duration blocked,
    bool shared_wait
) {
    using namespace std::chrono_literals;
    constexpr auto GROW_BELOW = 36ms, SHRINK_AT = 250ms, URGENT_AT = 1000ms;
    constexpr double TARGET_MS = 48.0;
    const uint32_t used = (std::max(GROUP_ROWS, submitted_rows) + GROUP_ROWS - 1) / GROUP_ROWS * GROUP_ROWS;
    if (blocked >= URGENT_AT) {
        this->rows_ = std::min(this->rows_, std::max(GROUP_ROWS, used / 4 / GROUP_ROWS * GROUP_ROWS));
        const double ms = std::chrono::duration<double, std::milli>(blocked).count();
        const double rate = static_cast<double>(submitted_rows) * this->terms_per_row_ / ms;
        this->terms_per_ms_ = this->terms_per_ms_ > 0 ? std::min(this->terms_per_ms_, rate) : rate;
        this->trend_ = 0;
        return;
    }
    // A drain can cover two submissions. Refine throughput gently when healthy, without single-packet step changes.
    if (shared_wait) {
        if (blocked > 0ms && latency > 0ms && latency < 2 * SHRINK_AT && this->terms_per_ms_ > 0 &&
            submitted_rows >= GROUP_ROWS) {
            const double ms = std::max(0.05, std::chrono::duration<double, std::milli>(latency).count());
            const double rate = static_cast<double>(submitted_rows) * this->terms_per_row_ / ms;
            this->terms_per_ms_ = 0.75 * this->terms_per_ms_ + 0.25 * rate;
        }
        return;
    }
    if (!(this->terms_per_ms_ > 0)) {
        if (submitted_rows < this->rows_ / 2 || (latency >= GROW_BELOW && blocked < latency / 2)) {
            return;
        }
        const double ms = std::max(0.05, std::chrono::duration<double, std::milli>(latency).count());
        const double gain = std::min(16.0, TARGET_MS / ms);
        const auto predicted = static_cast<uint64_t>(
            std::min<double>(this->max_rows_, static_cast<double>(submitted_rows) * gain)
        );
        this->rows_ = static_cast<uint32_t>(
            std::clamp<uint64_t>(predicted, GROUP_ROWS, this->max_rows_) / GROUP_ROWS * GROUP_ROWS
        );
        this->terms_per_ms_ = static_cast<double>(this->rows_) * this->terms_per_row_ / TARGET_MS;
        this->trend_ = 0;
        return;
    }
    // Short GPU duration establishes headroom. A long host interval with zero block cannot establish GPU pressure.
    if (blocked >= SHRINK_AT) {
        if (this->trend_ < 0) {
            const double ms = std::chrono::duration<double, std::milli>(std::max(latency, blocked)).count();
            const auto scaled = static_cast<uint64_t>(submitted_rows * (TARGET_MS / ms));
            const uint32_t floor = std::max(GROUP_ROWS, used / 4 / GROUP_ROWS * GROUP_ROWS);
            const uint32_t ceiling = std::max(GROUP_ROWS, used / 2 / GROUP_ROWS * GROUP_ROWS);
            this->rows_ = std::min(
                this->rows_, static_cast<uint32_t>(std::clamp<uint64_t>(scaled, floor, ceiling) / GROUP_ROWS * GROUP_ROWS)
            );
            this->terms_per_ms_ = static_cast<double>(this->rows_) * this->terms_per_row_ / TARGET_MS;
            this->trend_ = 0;
        } else {
            this->trend_ = -1;
        }
        return;
    }
    if (blocked > 0ms && submitted_rows >= std::min<uint32_t>(this->rows_ / 2, 65536u)) {
        const double ms = std::max(0.05, std::chrono::duration<double, std::milli>(latency).count());
        const double rate = static_cast<double>(submitted_rows) * this->terms_per_row_ / ms;
        this->terms_per_ms_ = 0.75 * this->terms_per_ms_ + 0.25 * rate;
    }
    const uint32_t full_rows = this->rows_ - std::min<uint32_t>(this->rows_ / 4, GROUP_ROWS - 1);
    const bool chunk_full = blocked > 0ms && submitted_rows >= 65536u;
    if (latency < GROW_BELOW && (submitted_rows >= full_rows || chunk_full) && this->rows_ < this->max_rows_) {
        const double ms = std::max(0.05, std::chrono::duration<double, std::milli>(latency).count());
        const double factor = std::min(2.0, TARGET_MS / ms);
        const auto scaled = static_cast<uint64_t>(
            std::min<double>(this->max_rows_, static_cast<double>(submitted_rows) * factor)
        );
        const auto next =
            static_cast<uint32_t>(std::clamp<uint64_t>(scaled, GROUP_ROWS, this->max_rows_) / GROUP_ROWS * GROUP_ROWS);
        if (next > this->rows_) {
            if (this->trend_ > 0) {
                this->rows_ = next;
                this->terms_per_ms_ =
                    std::max(this->terms_per_ms_, static_cast<double>(this->rows_) * this->terms_per_row_ / TARGET_MS);
                this->trend_ = 0;
            } else {
                this->trend_ = 1;
            }
            return;
        }
    }
    this->trend_ = 0;
}

struct EmeansGpu::Impl {
    gpu::ComputeDevice device;
    gpu::Queue& queue = this->device.default_queue();
    gpu::Fence fence = this->device.create_fence();
    std::span<const uint32_t> order;
    size_t columns, stride, capacity, chunk_rows;
    uint32_t active = 0;
    EmeansDispatchSize dispatch_size;
    storage::ScopedReservation host_reservation;
    gpu::Buffer centers, state, sums, closing, bins, members, pairs, upload, readback;
    gpu::ComputePipeline assignment, binning, offsets, reduce, update, splitting;
    gpu::DescriptorTable offset_table, update_table, split_table;
    struct Chunk {
        gpu::Buffer points, labels;
        gpu::DescriptorTable assignment, binning, reduce;
        uint32_t rows;
    };
    std::vector<Chunk> chunks;
    gpu::CommandList commands = this->device.create_commands();
    gpu::CommandList previous_commands = this->device.create_commands();
    struct Submission {
        uint64_t value = 0;
        uint32_t rows = 0;
        std::chrono::steady_clock::time_point gpu_start {};
    };
    Submission pending;
    uint32_t recorded_rows = 0, charged_rows = 0;

    Impl(
        FeatureView points, std::span<const float> weights, std::span<const uint32_t> permutation,
        const EmeansWorkspace& work
    )
        : order(permutation), columns(points.dimensions()), stride(work.stride), capacity(work.capacity),
          chunk_rows(work.chunk_rows) {
        const size_t row_bytes = (this->stride + 1) * sizeof(float);
        const size_t min_readback = std::max(work.center_bytes, work.member_bytes);
        const size_t preferred_readback =
            std::max(min_readback, std::min(this->order.size_bytes(), size_t { 16 } * 1024 * 1024));
        const bool uma = is_unified_memory_gpu(this->device.info());
        auto cache = storage::TieredCache::current();
        uint64_t persistent_bytes =
            static_cast<uint64_t>(work.center_bytes) + preferred_readback + (uma ? work.device_bytes : 0);
        this->host_reservation = cache->budget().reserve_compute(persistent_bytes);
        auto storage = [&](size_t bytes) { return this->device.create_buffer(bytes, Device, true); };
        this->centers = storage(work.center_bytes);
        this->state = storage(work.state_bytes);
        this->sums = storage(work.sum_bytes);
        this->closing = storage(work.sum_bytes);
        this->bins = storage(work.bin_bytes);
        this->members = storage(work.member_bytes);
        this->pairs = storage(work.pair_bytes);
        this->upload = this->device.create_buffer(work.center_bytes, Upload, true);
        try {
            this->readback = this->device.create_buffer(preferred_readback, Readback, true);
        } catch (const gpu::AllocationFailure&) {
            if (preferred_readback == min_readback) {
                throw;
            }
            this->readback = this->device.create_buffer(min_readback, Readback, true);
            persistent_bytes = static_cast<uint64_t>(work.center_bytes) + min_readback + (uma ? work.device_bytes : 0);
            this->host_reservation.shrink_to(persistent_bytes);
        }
        this->assignment = this->device.create_pipeline(
            { "emeans-assign", shaders::emeans_assign, { Read, Read, Read, ReadWrite }, 16,
                { { 0, static_cast<uint32_t>(this->stride / 4) } } }
        );
        this->binning =
            this->device.create_pipeline({ "emeans-bin", shaders::emeans_bin, { Read, ReadWrite, ReadWrite }, 12 });
        this->offsets = this->device.create_pipeline({ "emeans-offsets", shaders::emeans_offsets, { ReadWrite }, 4 });
        this->reduce = this->device.create_pipeline(
            { "emeans-reduce", shaders::emeans_reduce, { Read, Read, Read, ReadWrite }, 20 }
        );
        this->update = this->device.create_pipeline(
            { "emeans-update", shaders::emeans_update, { Read, ReadWrite, ReadWrite, ReadWrite }, 16 }
        );
        this->splitting =
            this->device.create_pipeline({ "emeans-split", shaders::emeans_split, { Read, ReadWrite, ReadWrite }, 12 });
        this->offset_table = table(this->device, this->offsets, this->bins);
        this->update_table = table(this->device, this->update, this->sums, this->closing, this->centers, this->state);
        this->split_table = table(this->device, this->splitting, this->pairs, this->centers, this->state);
        this->chunks.reserve((this->order.size() + this->chunk_rows - 1) / this->chunk_rows);
        for (size_t first = 0; first < this->order.size(); first += this->chunk_rows) {
            const auto count = std::min(this->chunk_rows, this->order.size() - first);
            auto& chunk = this->chunks.emplace_back();
            chunk.rows = static_cast<uint32_t>(count);
            chunk.points = storage(count * row_bytes);
            chunk.labels = storage(count * sizeof(uint32_t));
            chunk.assignment =
                table(this->device, this->assignment, chunk.points, this->centers, this->state, chunk.labels);
            chunk.binning = table(this->device, this->binning, chunk.labels, this->bins, this->members);
            chunk.reduce = table(this->device, this->reduce, chunk.points, this->bins, this->members, this->sums);
        }
        const size_t staging_bytes = this->chunk_rows * row_bytes;
        auto staging_res = cache->budget().reserve_compute(staging_bytes);
        auto staging = this->device.create_buffer(staging_bytes, Upload, true);
        gpu::Buffer staging_alt;
        storage::ScopedReservation staging_alt_res;
        const bool allow_staging_alt =
            this->chunks.size() > 1 &&
            (cache->budget().is_unlimited() || cache->budget().headroom_bytes() >= staging_bytes);
        if (allow_staging_alt) {
            try {
                staging_alt_res = cache->budget().reserve_compute(staging_bytes);
                staging_alt = this->device.create_buffer(staging_bytes, Upload, true);
            } catch (const gpu::AllocationFailure&) {
                staging_alt_res.release();
            }
        }
        this->commands.begin();
        try {
            size_t first = 0;
            for (auto& chunk : this->chunks) {
                pack_cluster_points(staging, points, this->order, first, chunk.rows, this->stride, weights);
                this->commands.copy(staging, chunk.points, chunk.points.size());
                if (staging_alt) {
                    this->submit(false);
                    std::swap(staging, staging_alt);
                } else {
                    this->sync();
                }
                first += chunk.rows;
            }
            this->wait(this->pending);
            this->pending = {};
        } catch (...) {
            drain_quietly(this->queue);
            this->pending = {};
            throw;
        }
    }

    ~Impl() {
        try {
            this->wait(this->pending);
        } catch (...) {
        }
    }

    void wait(
        const Submission& submission, uint32_t preceding_rows = 0, std::chrono::steady_clock::time_point chain_start = {},
        bool shared_wait = false
    ) {
        if (!submission.value) {
            return;
        }
        try {
            const bool busy = this->fence.completed_value() < submission.value;
            const auto wait_start = std::chrono::steady_clock::now();
            if (busy) {
                this->queue.wait_cpu(this->fence, submission.value);
            }
            const auto finish = busy ? std::chrono::steady_clock::now() : wait_start;
            if (this->pending.value > submission.value && busy) {
                this->pending.gpu_start = std::max(this->pending.gpu_start, finish);
            }
            const uint32_t total_rows = submission.rows + preceding_rows;
            if (total_rows) {
                const auto start = preceding_rows ? chain_start : submission.gpu_start;
                this->dispatch_size.observe(total_rows, finish - start, finish - wait_start, shared_wait);
            }
        } catch (...) {
            if (const auto rows = submission.rows + preceding_rows) {
                utility::logger().warn(
                    "SOG SH e-means GPU submission failed: ", this->active, " entries, ", rows, " rows"
                );
            }
            // Drain borrowed resources if possible, preserving the original fence error after device loss.
            drain_quietly(this->queue);
            throw;
        }
    }

    void submit(bool drain) {
        this->commands.end();
        const bool older_busy = this->pending.value && this->fence.completed_value() < this->pending.value;
        const auto now = std::chrono::steady_clock::now();
        Submission next { 0, this->recorded_rows, now };
        try {
            next.value = this->queue.submit(this->commands, this->fence);
        } catch (...) {
            if (next.rows) {
                utility::logger().warn(
                    "SOG SH e-means GPU submission failed: ", this->active, " entries, ", next.rows, " rows"
                );
            }
            throw;
        }
        std::swap(this->commands, this->previous_commands);
        const auto older = std::exchange(this->pending, next);
        // Latest completion also covers older work on this queue. Otherwise only
        // retire the slot we are about to record into, leaving the GPU running.
        if (drain) {
            if (older_busy && older.rows) {
                this->wait(this->pending, older.rows, older.gpu_start, this->pending.rows != 0);
            } else {
                if (older.rows) {
                    this->dispatch_size.observe(older.rows, now - older.gpu_start, {});
                }
                this->wait(this->pending);
            }
            this->pending = {};
        } else {
            this->wait(older);
        }
        this->recorded_rows = this->charged_rows = 0;
        this->commands.reset();
        this->commands.begin();
    }

    void sync() { this->submit(true); }

    void update_centers(Update mode, float alpha) {
        dispatch(
            this->commands, this->update, this->update_table, this->device.linear_groups(this->active, 128),
            std::array { this->active, static_cast<uint32_t>(this->stride), std::bit_cast<uint32_t>(alpha),
                static_cast<uint32_t>(mode) }
        );
    }

    void begin(const Centers& seeds) {
        this->active = static_cast<uint32_t>(seeds.rows());
        this->dispatch_size.reset(this->active, this->stride, this->chunk_rows);
        auto* packed = reinterpret_cast<float*>(this->upload.mapped_data());
        for (size_t entry = 0; entry < this->active; ++entry) {
            std::copy_n(seeds.row(static_cast<Eigen::Index>(entry)).data(), this->columns, packed);
            std::fill(packed + this->columns, packed + this->stride, 0.0f);
            packed += this->stride;
        }
        this->upload.flush();
        this->commands.copy(this->upload, this->centers, this->active * this->stride * sizeof(float));
        this->commands.fill(this->closing, 0, this->active * (this->stride + 1) * sizeof(float));
        this->update_centers(Initialize, 0);
    }

    void assign(Chunk& chunk, uint32_t offset, uint32_t count) {
        const uint32_t aligned = (count + 127) / 128 * 128;
        if (this->charged_rows && this->charged_rows + aligned > this->dispatch_size.rows()) {
            this->submit(false);
        }
        while (count) {
            const uint32_t rows = std::min(count, this->dispatch_size.rows() - this->charged_rows);
            dispatch_cluster(this->commands, this->assignment, chunk.assignment, rows, this->active, offset, offset);
            this->recorded_rows += rows;
            this->charged_rows += (rows + 127) / 128 * 128;
            offset += rows;
            count -= rows;
            if (count) {
                this->submit(false);
            }
        }
    }

    void batch(size_t first, size_t count, float alpha, bool last) {
        this->commands.fill(this->sums, 0, this->active * (this->stride + 1) * sizeof(float));
        const auto groups_y = 1 + (this->active - 1) / this->device.limits().workgroup_count[0];
        const auto groups_x = 1 + (this->active - 1) / groups_y;
        const std::array reduce_groups { groups_x, groups_y, 1u };
        while (count) {
            auto& chunk = this->chunks[first / this->chunk_rows];
            const auto offset = static_cast<uint32_t>(first % this->chunk_rows);
            const auto length = static_cast<uint32_t>(std::min<size_t>(count, chunk.rows - offset));
            // Keep a chunk's binning and reduction fused with its final assignment slice.
            this->assign(chunk, offset, length);
            this->commands.fill(this->bins, 0, (2 * this->active + 1) * sizeof(uint32_t));
            const auto point_groups = this->device.linear_groups(length, 128);
            dispatch(this->commands, this->binning, chunk.binning, point_groups, std::array { length, offset, 0u });
            dispatch(
                this->commands, this->offsets, this->offset_table, this->device.linear_groups(this->active, 128),
                std::array { this->active }
            );
            dispatch(this->commands, this->binning, chunk.binning, point_groups, std::array { length, offset, 1u });
            dispatch(
                this->commands, this->reduce, chunk.reduce, reduce_groups,
                std::array { this->active, static_cast<uint32_t>(this->stride), offset,
                    static_cast<uint32_t>(static_cast<size_t>(chunk.rows) * this->stride), groups_x }
            );
            if (this->charged_rows >= this->dispatch_size.rows()) {
                this->submit(false);
            }
            first += length;
            if (first == this->order.size()) {
                first = 0;
            }
            count -= length;
        }
        this->update_centers(last ? LastEpoch : Train, alpha);
    }

    void read_usage(std::span<float> usage) {
        this->commands.copy(this->state, this->readback, usage.size_bytes(), usage.size_bytes());
        this->sync();
        this->readback.read_into(std::as_writable_bytes(usage));
    }

    void split(std::span<const Split> splits) {
        if (splits.empty()) {
            return;
        }
        this->upload.upload(std::as_bytes(splits));
        this->commands.copy(this->upload, this->pairs, splits.size_bytes());
        const auto count = static_cast<uint32_t>(splits.size());
        dispatch(
            this->commands, this->splitting, this->split_table, this->device.linear_groups(count, 128),
            std::array { count, static_cast<uint32_t>(this->stride), this->active }
        );
    }

    Clustering finish() {
        this->update_centers(Finish, 0);
        std::vector<float> packed(this->active * this->stride);
        auto center_bytes = std::as_writable_bytes(std::span(packed));
        Clustering result { Centers(static_cast<Eigen::Index>(this->active), static_cast<Eigen::Index>(this->columns)),
            std::vector<uint32_t>(this->order.size()) };
        std::vector<uint32_t> window(this->readback.size() / sizeof(uint32_t));
        size_t chunk_index = 0, point_offset = 0, write_offset = center_bytes.size();
        this->commands.copy(this->centers, this->readback, center_bytes.size());
        for (;;) {
            size_t window_rows = 0;
            const size_t label_start = write_offset;
            while (chunk_index < this->chunks.size() &&
                   write_offset + this->chunks[chunk_index].labels.size() <= this->readback.size()) {
                const auto& chunk = this->chunks[chunk_index++];
                this->commands.copy(chunk.labels, this->readback, chunk.labels.size(), 0, write_offset);
                write_offset += chunk.labels.size();
                window_rows += chunk.rows;
            }
            this->sync();
            if (!center_bytes.empty()) {
                this->readback.read_into(center_bytes);
                for (size_t entry = 0; entry < this->active; ++entry) {
                    std::copy_n(
                        packed.data() + entry * this->stride, this->columns,
                        result.centroids.row(static_cast<Eigen::Index>(entry)).data()
                    );
                }
                center_bytes = {};
            }
            if (window_rows) {
                auto labels = std::span(window).first(window_rows);
                this->readback.read_into(std::as_writable_bytes(labels), label_start);
                for (size_t row = 0; row < window_rows; ++row) {
                    result.labels[this->order[point_offset + row]] = labels[row];
                }
                point_offset += window_rows;
            }
            if (chunk_index == this->chunks.size()) {
                break;
            }
            write_offset = 0;
        }
        this->active = 0;
        return result;
    }
};

EmeansGpu::EmeansGpu(
    FeatureView points, std::span<const float> weights, std::span<const uint32_t> order, const EmeansWorkspace& workspace
)
    : impl_(std::make_unique<Impl>(points, weights, order, workspace)) {}
EmeansGpu::~EmeansGpu() = default;
void EmeansGpu::begin(const Centers& seeds) { this->impl_->begin(seeds); }
void EmeansGpu::batch(size_t first, size_t count, float alpha, bool closing) {
    this->impl_->batch(first, count, alpha, closing);
}
void EmeansGpu::revive(std::span<float> usage, SplitSelector choose) {
    this->impl_->read_usage(usage);
    this->impl_->split(choose(usage));
}
Clustering EmeansGpu::finish() { return this->impl_->finish(); }
} // namespace splat_transform::spatial
