export module splat_transform.spatial.emeans_gpu;

import std;
import splat_transform.third_party.eigen;
import splat_transform.utility;
import splat_transform.storage;
import splat_transform.gpu;
import splat_transform.shaders.emeans_assign;
import splat_transform.shaders.emeans_bin;
import splat_transform.shaders.emeans_offsets;
import splat_transform.shaders.emeans_reduce;
import splat_transform.shaders.emeans_split;
import splat_transform.shaders.emeans_update;
import splat_transform.spatial.core;
import splat_transform.spatial.cluster_gpu;

namespace splat_transform::spatial {

using Centers = decltype(Clustering::centroids);

enum class UpdateMode : uint32_t {
    Initialize,
    Train,
    LastEpoch,
    Finish
};

template<typename... Buffers>
gpu::DescriptorTable make_descriptor_table(
    const gpu::ComputeDevice& device, const gpu::ComputePipeline& pipeline, const Buffers&... buffers
) {
    return device.create_descriptor_table(pipeline, std::array { gpu::BufferRange { &buffers }... });
}

template<size_t Size>
void dispatch_emeans(
    gpu::CommandList& commands, const gpu::ComputePipeline& pipeline, const gpu::DescriptorTable& bindings,
    std::array<uint32_t, 3> groups, const std::array<uint32_t, Size>& parameters
) {
    commands.bind_pipeline(pipeline);
    commands.bind_descriptor_table(bindings);
    commands.push_constants(std::as_bytes(std::span(parameters)));
    commands.dispatch(groups);
}

export struct EmeansWorkspace {
    static constexpr size_t DEFAULT_CHUNK_ROWS = 65536;
    size_t capacity, stride, chunk_rows;
    size_t center_bytes, state_bytes, sum_bytes, bin_bytes, member_bytes, pair_bytes;
    size_t device_bytes;

    static EmeansWorkspace plan(
        size_t rows, size_t columns, size_t capacity, size_t max_chunk_rows, ClusterLimits limits
    ) {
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
        work.pair_bytes = std::max(1uz, capacity / 2) * sizeof(std::array<uint32_t, 2>);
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

    static EmeansWorkspace for_device(FeatureView points, size_t capacity, size_t max_chunk_rows = DEFAULT_CHUNK_ROWS) {
        const gpu::ComputeDevice device;
        const auto limits = device.limits();
        const bool uma = device.info().unified_memory;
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
        auto work = plan(
            points.rows(), points.dimensions(), capacity, max_chunk_rows,
            { limits.storage_buffer_bytes, limits.workgroup_count[0], budget }
        );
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
                    utility::format_size(static_cast<size_t>(std::min<uint64_t>(mem_budget.limit_bytes(), std::numeric_limits<size_t>::max()))) +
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
};

export class EmeansDispatchSize {
public:
    void reset(uint32_t entries, size_t stride, size_t chunk_rows) {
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

    uint32_t rows() const { return this->rows_; }

    void observe(
        uint32_t submitted_rows, std::chrono::steady_clock::duration latency, std::chrono::steady_clock::duration blocked,
        bool shared_wait = false
    ) {
        using namespace std::chrono_literals;
        constexpr auto GROW_BELOW = 36ms, SHRINK_AT = 250ms, URGENT_AT = 1000ms;
        constexpr double TARGET_MS = 48.0;
        const uint32_t used = (std::max(GROUP_ROWS, submitted_rows) + GROUP_ROWS - 1) / GROUP_ROWS * GROUP_ROWS;
        if (blocked >= URGENT_AT) {
            this->rows_ = std::min(this->rows_, std::max(GROUP_ROWS, used / 4 / GROUP_ROWS * GROUP_ROWS));
            const double ms = std::chrono::duration<double, std::milli>(blocked).count();
            const double rate = static_cast<double>(submitted_rows) * static_cast<double>(this->terms_per_row_) / ms;
            this->terms_per_ms_ = this->terms_per_ms_ > 0 ? std::min(this->terms_per_ms_, rate) : rate;
            this->trend_ = 0;
            return;
        }
        // A drain can cover two submissions. Refine throughput gently when healthy, without single-packet step changes.
        if (shared_wait) {
            if (blocked > 0ms && latency > 0ms && latency < 2 * SHRINK_AT && this->terms_per_ms_ > 0 &&
                submitted_rows >= GROUP_ROWS) {
                const double ms = std::max(0.05, std::chrono::duration<double, std::milli>(latency).count());
                const double rate = static_cast<double>(submitted_rows) * static_cast<double>(this->terms_per_row_) / ms;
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
            this->terms_per_ms_ = static_cast<double>(this->rows_) * static_cast<double>(this->terms_per_row_) / TARGET_MS;
            this->trend_ = 0;
            return;
        }
        // Short GPU duration establishes headroom. A long host interval with zero block cannot establish GPU pressure.
        if (blocked >= SHRINK_AT) {
            if (this->trend_ < 0) {
                const double ms = std::chrono::duration<double, std::milli>(std::max(latency, blocked)).count();
                const auto scaled = static_cast<uint64_t>(static_cast<double>(submitted_rows) * (TARGET_MS / ms));
                const uint32_t floor = std::max(GROUP_ROWS, used / 4 / GROUP_ROWS * GROUP_ROWS);
                const uint32_t ceiling = std::max(GROUP_ROWS, used / 2 / GROUP_ROWS * GROUP_ROWS);
                this->rows_ = std::min(
                    this->rows_, static_cast<uint32_t>(std::clamp<uint64_t>(scaled, floor, ceiling) / GROUP_ROWS * GROUP_ROWS)
                );
                this->terms_per_ms_ = static_cast<double>(this->rows_) * static_cast<double>(this->terms_per_row_) / TARGET_MS;
                this->trend_ = 0;
            } else {
                this->trend_ = -1;
            }
            return;
        }
        if (blocked > 0ms && submitted_rows >= std::min<uint32_t>(this->rows_ / 2, 65536u)) {
            const double ms = std::max(0.05, std::chrono::duration<double, std::milli>(latency).count());
            const double rate = static_cast<double>(submitted_rows) * static_cast<double>(this->terms_per_row_) / ms;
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
                    this->terms_per_ms_ = std::max(
                        this->terms_per_ms_, static_cast<double>(this->rows_) * static_cast<double>(this->terms_per_row_) / TARGET_MS
                    );
                    this->trend_ = 0;
                } else {
                    this->trend_ = 1;
                }
                return;
            }
        }
        this->trend_ = 0;
    }

private:
    static constexpr uint32_t GROUP_ROWS = 128;
    uint32_t rows_ = GROUP_ROWS, max_rows_ = GROUP_ROWS;
    uint64_t terms_per_row_ = 0;
    double terms_per_ms_ = 0;
    int trend_ = 0;
};

export class EmeansGpu {
public:
    using Split = std::array<uint32_t, 2>;
    using SplitSelector = std::move_only_function<std::vector<Split>(std::span<const float>)>;

    // Pass a permutation of the point rows and weights in original row order.
    EmeansGpu(
        FeatureView points, std::span<const float> weights, std::span<const uint32_t> order,
        const EmeansWorkspace& workspace
    )
        : order_(order), columns_(points.dimensions()), stride_(workspace.stride), capacity_(workspace.capacity),
          chunk_rows_(workspace.chunk_rows) {
        using enum gpu::BufferAccess;
        using enum gpu::BufferMemory;

        const size_t row_bytes = (this->stride_ + 1) * sizeof(float);
        const size_t min_readback = std::max(workspace.center_bytes, workspace.member_bytes);
        const size_t preferred_readback =
            std::max(min_readback, std::min(this->order_.size_bytes(), 16uz * 1024 * 1024));
        const bool uma = this->device_.info().unified_memory;
        auto cache = storage::TieredCache::current();
        uint64_t persistent_bytes =
            static_cast<uint64_t>(workspace.center_bytes) + preferred_readback + (uma ? workspace.device_bytes : 0);
        this->host_reservation_ = cache->budget().reserve_compute(persistent_bytes);
        auto storage_buf = [&](size_t bytes) { return this->device_.create_buffer(bytes, Device, true); };
        this->centers_ = storage_buf(workspace.center_bytes);
        this->state_ = storage_buf(workspace.state_bytes);
        this->sums_ = storage_buf(workspace.sum_bytes);
        this->closing_ = storage_buf(workspace.sum_bytes);
        this->bins_ = storage_buf(workspace.bin_bytes);
        this->members_ = storage_buf(workspace.member_bytes);
        this->pairs_ = storage_buf(workspace.pair_bytes);
        this->upload_ = this->device_.create_buffer(workspace.center_bytes, Upload, true);
        try {
            this->readback_ = this->device_.create_buffer(preferred_readback, Readback, true);
        } catch (const gpu::AllocationFailure&) {
            if (preferred_readback == min_readback) {
                throw;
            }
            this->readback_ = this->device_.create_buffer(min_readback, Readback, true);
            persistent_bytes =
                static_cast<uint64_t>(workspace.center_bytes) + min_readback + (uma ? workspace.device_bytes : 0);
            this->host_reservation_.shrink_to(persistent_bytes);
        }
        this->assignment_ = this->device_.create_pipeline(
            { "emeans-assign", shaders::emeans_assign, { Read, Read, Read, ReadWrite }, 16,
                { { 0, static_cast<uint32_t>(this->stride_ / 4) } } }
        );
        this->binning_ =
            this->device_.create_pipeline({ "emeans-bin", shaders::emeans_bin, { Read, ReadWrite, ReadWrite }, 12 });
        this->offsets_ = this->device_.create_pipeline({ "emeans-offsets", shaders::emeans_offsets, { ReadWrite }, 4 });
        this->reduce_ = this->device_.create_pipeline(
            { "emeans-reduce", shaders::emeans_reduce, { Read, Read, Read, ReadWrite }, 20 }
        );
        this->update_ = this->device_.create_pipeline(
            { "emeans-update", shaders::emeans_update, { Read, ReadWrite, ReadWrite, ReadWrite }, 16 }
        );
        this->splitting_ =
            this->device_.create_pipeline({ "emeans-split", shaders::emeans_split, { Read, ReadWrite, ReadWrite }, 12 });
        this->offset_table_ = make_descriptor_table(this->device_, this->offsets_, this->bins_);
        this->update_table_ =
            make_descriptor_table(this->device_, this->update_, this->sums_, this->closing_, this->centers_, this->state_);
        this->split_table_ = make_descriptor_table(this->device_, this->splitting_, this->pairs_, this->centers_, this->state_);
        this->chunks_.reserve((this->order_.size() + this->chunk_rows_ - 1) / this->chunk_rows_);
        for (size_t first = 0; first < this->order_.size(); first += this->chunk_rows_) {
            const auto count = std::min(this->chunk_rows_, this->order_.size() - first);
            auto& chunk = this->chunks_.emplace_back();
            chunk.rows = static_cast<uint32_t>(count);
            chunk.points = storage_buf(count * row_bytes);
            chunk.labels = storage_buf(count * sizeof(uint32_t));
            chunk.assignment =
                make_descriptor_table(this->device_, this->assignment_, chunk.points, this->centers_, this->state_, chunk.labels);
            chunk.binning = make_descriptor_table(this->device_, this->binning_, chunk.labels, this->bins_, this->members_);
            chunk.reduce =
                make_descriptor_table(this->device_, this->reduce_, chunk.points, this->bins_, this->members_, this->sums_);
        }
        const size_t staging_bytes = this->chunk_rows_ * row_bytes;
        auto staging_res = cache->budget().reserve_compute(staging_bytes);
        auto staging = this->device_.create_buffer(staging_bytes, Upload, true);
        gpu::Buffer staging_alt;
        storage::ScopedReservation staging_alt_res;
        const bool allow_staging_alt =
            this->chunks_.size() > 1 &&
            (cache->budget().is_unlimited() || cache->budget().headroom_bytes() >= staging_bytes);
        if (allow_staging_alt) {
            try {
                staging_alt_res = cache->budget().reserve_compute(staging_bytes);
                staging_alt = this->device_.create_buffer(staging_bytes, Upload, true);
            } catch (const gpu::AllocationFailure&) {
                staging_alt_res.release();
            }
        }
        this->commands_.begin();
        try {
            size_t first = 0;
            for (auto& chunk : this->chunks_) {
                pack_cluster_points(staging, points, this->order_, first, chunk.rows, this->stride_, weights);
                this->commands_.copy(staging, chunk.points, chunk.points.size());
                if (staging_alt) {
                    this->submit(false);
                    std::swap(staging, staging_alt);
                } else {
                    this->sync();
                }
                first += chunk.rows;
            }
            this->wait(this->pending_);
            this->pending_ = {};
        } catch (...) {
            gpu::drain_quietly(this->queue_);
            this->pending_ = {};
            throw;
        }
    }

    ~EmeansGpu() {
        try {
            this->wait(this->pending_);
        } catch (...) {
        }
    }

    EmeansGpu(const EmeansGpu&) = delete;
    EmeansGpu& operator=(const EmeansGpu&) = delete;

    void begin(const decltype(Clustering::centroids)& seeds) {
        this->active_ = static_cast<uint32_t>(seeds.rows());
        this->dispatch_size_.reset(this->active_, this->stride_, this->chunk_rows_);
        auto* packed = reinterpret_cast<float*>(this->upload_.mapped_data());
        for (size_t entry = 0; entry < this->active_; ++entry) {
            std::copy_n(seeds.row(static_cast<Eigen::Index>(entry)).data(), this->columns_, packed);
            std::fill(packed + this->columns_, packed + this->stride_, 0.0f);
            packed += this->stride_;
        }
        this->upload_.flush();
        this->commands_.copy(this->upload_, this->centers_, this->active_ * this->stride_ * sizeof(float));
        this->commands_.fill(this->closing_, 0, this->active_ * (this->stride_ + 1) * sizeof(float));
        this->update_centers(UpdateMode::Initialize, 0);
    }

    void batch(size_t first, size_t count, float alpha, bool closing) {
        this->commands_.fill(this->sums_, 0, this->active_ * (this->stride_ + 1) * sizeof(float));
        const auto groups_y = 1 + (this->active_ - 1) / this->device_.limits().workgroup_count[0];
        const auto groups_x = 1 + (this->active_ - 1) / groups_y;
        const std::array reduce_groups { groups_x, groups_y, 1u };
        while (count) {
            auto& chunk = this->chunks_[first / this->chunk_rows_];
            const auto offset = static_cast<uint32_t>(first % this->chunk_rows_);
            const auto length = static_cast<uint32_t>(std::min<size_t>(count, chunk.rows - offset));
            // Keep a chunk's binning and reduction fused with its final assignment slice.
            this->assign(chunk, offset, length);
            this->commands_.fill(this->bins_, 0, (2 * this->active_ + 1) * sizeof(uint32_t));
            const auto point_groups = this->device_.linear_groups(length, 128);
            dispatch_emeans(this->commands_, this->binning_, chunk.binning, point_groups, std::array { length, offset, 0u });
            dispatch_emeans(
                this->commands_, this->offsets_, this->offset_table_, this->device_.linear_groups(this->active_, 128),
                std::array { this->active_ }
            );
            dispatch_emeans(this->commands_, this->binning_, chunk.binning, point_groups, std::array { length, offset, 1u });
            dispatch_emeans(
                this->commands_, this->reduce_, chunk.reduce, reduce_groups,
                std::array { this->active_, static_cast<uint32_t>(this->stride_), offset,
                    static_cast<uint32_t>(static_cast<size_t>(chunk.rows) * this->stride_), groups_x }
            );
            if (this->charged_rows_ >= this->dispatch_size_.rows()) {
                this->submit(false);
            }
            first += length;
            if (first == this->order_.size()) {
                first = 0;
            }
            count -= length;
        }
        this->update_centers(closing ? UpdateMode::LastEpoch : UpdateMode::Train, alpha);
    }

    void revive(std::span<float> usage, SplitSelector choose) {
        this->read_usage(usage);
        this->split(choose(usage));
    }

    Clustering finish() {
        this->update_centers(UpdateMode::Finish, 0);
        std::vector<float> packed(this->active_ * this->stride_);
        auto center_bytes = std::as_writable_bytes(std::span(packed));
        Clustering result {
            Centers(static_cast<Eigen::Index>(this->active_), static_cast<Eigen::Index>(this->columns_)),
            std::vector<uint32_t>(this->order_.size())
        };
        std::vector<uint32_t> window(this->readback_.size() / sizeof(uint32_t));
        size_t chunk_index = 0, point_offset = 0, write_offset = center_bytes.size();
        this->commands_.copy(this->centers_, this->readback_, center_bytes.size());
        for (;;) {
            size_t window_rows = 0;
            const size_t label_start = write_offset;
            while (chunk_index < this->chunks_.size() &&
                   write_offset + this->chunks_[chunk_index].labels.size() <= this->readback_.size()) {
                const auto& chunk = this->chunks_[chunk_index++];
                this->commands_.copy(chunk.labels, this->readback_, chunk.labels.size(), 0, write_offset);
                write_offset += chunk.labels.size();
                window_rows += chunk.rows;
            }
            this->sync();
            if (!center_bytes.empty()) {
                this->readback_.read_into(center_bytes);
                for (size_t entry = 0; entry < this->active_; ++entry) {
                    std::copy_n(
                        packed.data() + entry * this->stride_, this->columns_,
                        result.centroids.row(static_cast<Eigen::Index>(entry)).data()
                    );
                }
                center_bytes = {};
            }
            if (window_rows) {
                auto labels = std::span(window).first(window_rows);
                this->readback_.read_into(std::as_writable_bytes(labels), label_start);
                for (size_t row = 0; row < window_rows; ++row) {
                    result.labels[this->order_[point_offset + row]] = labels[row];
                }
                point_offset += window_rows;
            }
            if (chunk_index == this->chunks_.size()) {
                break;
            }
            write_offset = 0;
        }
        this->active_ = 0;
        return result;
    }

private:
    struct Chunk {
        gpu::Buffer points, labels;
        gpu::DescriptorTable assignment, binning, reduce;
        uint32_t rows;
    };

    struct Submission {
        uint64_t value = 0;
        uint32_t rows = 0;
        std::chrono::steady_clock::time_point gpu_start {};
    };

    void wait(
        const Submission& submission, uint32_t preceding_rows = 0, std::chrono::steady_clock::time_point chain_start = {},
        bool shared_wait = false
    ) {
        if (!submission.value) {
            return;
        }
        try {
            const bool busy = this->fence_.completed_value() < submission.value;
            const auto wait_start = std::chrono::steady_clock::now();
            if (busy) {
                this->queue_.wait_cpu(this->fence_, submission.value);
            }
            const auto finish = busy ? std::chrono::steady_clock::now() : wait_start;
            if (this->pending_.value > submission.value && busy) {
                this->pending_.gpu_start = std::max(this->pending_.gpu_start, finish);
            }
            const uint32_t total_rows = submission.rows + preceding_rows;
            if (total_rows) {
                const auto start = preceding_rows ? chain_start : submission.gpu_start;
                this->dispatch_size_.observe(total_rows, finish - start, finish - wait_start, shared_wait);
            }
        } catch (...) {
            if (const auto rows = submission.rows + preceding_rows) {
                utility::logger().warn(
                    "SOG SH e-means GPU submission failed: ", this->active_, " entries, ", rows, " rows"
                );
            }
            // Drain borrowed resources if possible, preserving the original fence error after device loss.
            gpu::drain_quietly(this->queue_);
            throw;
        }
    }

    void submit(bool drain) {
        this->commands_.end();
        const bool older_busy = this->pending_.value && this->fence_.completed_value() < this->pending_.value;
        const auto now = std::chrono::steady_clock::now();
        Submission next { 0, this->recorded_rows_, now };
        try {
            next.value = this->queue_.submit(this->commands_, this->fence_);
        } catch (...) {
            if (next.rows) {
                utility::logger().warn(
                    "SOG SH e-means GPU submission failed: ", this->active_, " entries, ", next.rows, " rows"
                );
            }
            throw;
        }
        std::swap(this->commands_, this->previous_commands_);
        const auto older = std::exchange(this->pending_, next);
        // Latest completion also covers older work on this queue. Otherwise only
        // retire the slot we are about to record into, leaving the GPU running.
        if (drain) {
            if (older_busy && older.rows) {
                this->wait(this->pending_, older.rows, older.gpu_start, this->pending_.rows != 0);
            } else {
                if (older.rows) {
                    this->dispatch_size_.observe(older.rows, now - older.gpu_start, {});
                }
                this->wait(this->pending_);
            }
            this->pending_ = {};
        } else {
            this->wait(older);
        }
        this->recorded_rows_ = this->charged_rows_ = 0;
        this->commands_.reset();
        this->commands_.begin();
    }

    void sync() { this->submit(true); }

    void update_centers(UpdateMode mode, float alpha) {
        dispatch_emeans(
            this->commands_, this->update_, this->update_table_, this->device_.linear_groups(this->active_, 128),
            std::array { this->active_, static_cast<uint32_t>(this->stride_), std::bit_cast<uint32_t>(alpha),
                std::to_underlying(mode) }
        );
    }

    void assign(Chunk& chunk, uint32_t offset, uint32_t count) {
        const uint32_t aligned = (count + 127) / 128 * 128;
        if (this->charged_rows_ && this->charged_rows_ + aligned > this->dispatch_size_.rows()) {
            this->submit(false);
        }
        while (count) {
            const uint32_t rows = std::min(count, this->dispatch_size_.rows() - this->charged_rows_);
            dispatch_cluster(
                this->commands_, this->assignment_, chunk.assignment, rows, this->active_, offset, offset
            );
            this->recorded_rows_ += rows;
            this->charged_rows_ += (rows + 127) / 128 * 128;
            offset += rows;
            count -= rows;
            if (count) {
                this->submit(false);
            }
        }
    }

    void read_usage(std::span<float> usage) {
        this->commands_.copy(this->state_, this->readback_, usage.size_bytes(), usage.size_bytes());
        this->sync();
        this->readback_.read_into(std::as_writable_bytes(usage));
    }

    void split(std::span<const Split> splits) {
        if (splits.empty()) {
            return;
        }
        this->upload_.upload(std::as_bytes(splits));
        this->commands_.copy(this->upload_, this->pairs_, splits.size_bytes());
        const auto count = static_cast<uint32_t>(splits.size());
        dispatch_emeans(
            this->commands_, this->splitting_, this->split_table_, this->device_.linear_groups(count, 128),
            std::array { count, static_cast<uint32_t>(this->stride_), this->active_ }
        );
    }

    gpu::ComputeDevice device_;
    gpu::Queue& queue_ = this->device_.default_queue();
    gpu::Fence fence_ = this->device_.create_fence();
    std::span<const uint32_t> order_;
    size_t columns_, stride_, capacity_, chunk_rows_;
    uint32_t active_ = 0;
    EmeansDispatchSize dispatch_size_;
    storage::ScopedReservation host_reservation_;
    gpu::Buffer centers_, state_, sums_, closing_, bins_, members_, pairs_, upload_, readback_;
    gpu::ComputePipeline assignment_, binning_, offsets_, reduce_, update_, splitting_;
    gpu::DescriptorTable offset_table_, update_table_, split_table_;
    std::vector<Chunk> chunks_;
    gpu::CommandList commands_ = this->device_.create_commands();
    gpu::CommandList previous_commands_ = this->device_.create_commands();
    Submission pending_;
    uint32_t recorded_rows_ = 0, charged_rows_ = 0;
};

} // namespace splat_transform::spatial
