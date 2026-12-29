#include "cluster_gpu.h"
#include "cluster_schedule.h"
#include <gpu/compute.h>
#include <shaders/cluster.h>
#include <storage/tiered_cache.h>
#include <utility/logger.h>
#include <utility/parallel.h>
#include <utility/string.h>
#include <algorithm>
#include <chrono>
#include <deque>
#include <limits>

namespace splat_transform::spatial {
bool is_unified_memory_gpu(const gpu::DeviceInfo& info) noexcept {
#if defined(__APPLE__)
    (void)info;
    return true;
#else
    if (info.vendor_id == 0x106Bu || info.vendor_id == 0x1414u || info.vendor_id == 0x10005u ||
        info.vendor_id == 0x4D4F4351u || info.vendor_id == 0x5143u) {
        return true;
    }
    const auto lower_name = utility::lower(info.name);
    if (lower_name.find("llvmpipe") != std::string::npos ||
        lower_name.find("swiftshader") != std::string::npos ||
        lower_name.find("basic render") != std::string::npos ||
        lower_name.find("uhd graphics") != std::string::npos ||
        lower_name.find("iris") != std::string::npos ||
        lower_name.find("hd graphics") != std::string::npos ||
        lower_name.find("arc(tm) graphics") != std::string::npos ||
        lower_name.find("arc graphics") != std::string::npos ||
        lower_name.find("arc(tm) 130v") != std::string::npos ||
        lower_name.find("arc(tm) 140v") != std::string::npos ||
        lower_name.find("arc(tm) 130t") != std::string::npos ||
        lower_name.find("arc(tm) 140t") != std::string::npos ||
        lower_name.find("radeon(tm) graphics") != std::string::npos ||
        lower_name.find("radeon graphics") != std::string::npos ||
        lower_name.find("radeon(tm) vega") != std::string::npos ||
        lower_name.find("adreno") != std::string::npos ||
        lower_name.find("qualcomm") != std::string::npos ||
        lower_name.find("mali") != std::string::npos ||
        lower_name.find("freedreno") != std::string::npos ||
        lower_name.find("panfrost") != std::string::npos ||
        lower_name.find("apple ") != std::string::npos) {
        return true;
    }
    if (info.vendor_id == 0x1002u && lower_name.find("radeon") != std::string::npos &&
        lower_name.find(" rx ") == std::string::npos) {
        return lower_name.find("660m") != std::string::npos ||
               lower_name.find("680m") != std::string::npos ||
               lower_name.find("740m") != std::string::npos ||
               lower_name.find("760m") != std::string::npos ||
               lower_name.find("780m") != std::string::npos ||
               lower_name.find("880m") != std::string::npos ||
               lower_name.find("890m") != std::string::npos ||
               lower_name.find("8050s") != std::string::npos ||
               lower_name.find("8060s") != std::string::npos;
    }
    return false;
#endif
}

size_t cluster_tile(const gpu::ComputeDevice& device, size_t stride) {
    size_t tile = 128;
    while (tile * (stride + 1) * sizeof(float) > device.limits().shared_memory_bytes && tile > 1) {
        tile /= 2;
    }
    return tile;
}

gpu::ComputePipeline make_cluster_pipeline(const gpu::ComputeDevice& device, size_t stride, size_t tile) {
    const auto variant = std::ranges::find_if(shaders::cluster_variants, [&](const auto& shader) {
        return shader.columns == stride / 4 && shader.tile == tile;
    });
    using enum gpu::BufferAccess;
    return device.create_pipeline({ std::string(variant->name), variant->code, { Read, Read, Read, ReadWrite }, 16 });
}

void dispatch_cluster(
    gpu::CommandList& commands, const gpu::ComputePipeline& pipeline, const gpu::DescriptorTable& table, uint32_t count,
    uint32_t active, uint32_t point_offset, uint32_t label_offset
) {
    const std::array parameters { count, active, point_offset, label_offset };
    commands.bind_pipeline(pipeline);
    commands.bind_descriptor_table(table);
    commands.push_constants(std::as_bytes(std::span(parameters)));
    commands.dispatch({ (count + 127) / 128, 1, 1 });
}

void pack_cluster_points(
    const gpu::Buffer& upload, FeatureView points, std::span<const uint32_t> order, size_t start, size_t count,
    size_t stride, std::span<const float> weights
) {
    auto* packed = reinterpret_cast<float*>(upload.mapped_data());
    const size_t dims = points.dimensions();
    const auto& perm = points.permutation();
    auto pack = [&](size_t begin, size_t end) {
        size_t cached_page = std::numeric_limits<size_t>::max();
        FeatureView::ChunkLease lease;
        for (size_t row = begin; row < end; ++row) {
            const size_t source = order.empty() ? start + row : static_cast<size_t>(order[start + row]);
            const size_t page = source >> splat::Splat::PAGE_SHIFT;
            const size_t local = source & splat::Splat::PAGE_MASK;
            if (page != cached_page) {
                lease = points.pin_chunk(page, storage::PinHint::Streaming);
                cached_page = page;
            }
            float* features = packed + row * stride;
            const auto sh = lease.sh_row(local);
            for (size_t column = 0; column < dims; ++column) {
                features[column] = sh[perm[column]];
            }
            std::fill(features + dims, features + stride, 0.0f);
            if (!weights.empty()) {
                packed[count * stride + row] = weights[source];
            }
        }
    };
    const uint64_t page_bytes =
        static_cast<uint64_t>(splat::Splat::PAGE_ROWS) * std::max<size_t>(1, dims) * sizeof(float);
    const auto max_workers = utility::threading::default_pool().thread_count();
    const auto safe_workers =
        storage::TieredCache::current()->budget().recommended_concurrency(page_bytes, static_cast<uint32_t>(max_workers));
    if (count > 8192 && max_workers > 4 && safe_workers > 1) {
        utility::threading::parallel_chunks(count, 8192, pack, safe_workers);
    } else {
        pack(0, count);
    }
    upload.flush();
}

void copy_points_sorted(
    FeatureView points, std::span<std::pair<size_t, size_t>> row_to_entry,
    Eigen::Matrix<float, Eigen::Dynamic, Eigen::Dynamic, Eigen::RowMajor>& centers
) {
    std::ranges::sort(row_to_entry, {}, &std::pair<size_t, size_t>::first);
    const size_t dims = points.dimensions();
    size_t cached_page = std::numeric_limits<size_t>::max();
    FeatureView::ChunkLease lease;
    for (const auto& [row, entry] : row_to_entry) {
        const size_t page = row >> splat::Splat::PAGE_SHIFT;
        const size_t local = row & splat::Splat::PAGE_MASK;
        if (page != cached_page) {
            lease = points.pin_chunk(page, storage::PinHint::Streaming);
            cached_page = page;
        }
        auto dst = centers.row(static_cast<Eigen::Index>(entry));
        for (size_t column = 0; column < dims; ++column) {
            dst[static_cast<Eigen::Index>(column)] = lease(local, column);
        }
    }
}

struct ClusterSession::Impl {
    Impl(FeatureView points, size_t centroid_count, size_t max_batch_rows, std::span<const uint32_t> order)
        : points_(points), order_(order), columns_(points.dimensions()), rows_(points.rows()),
          centroid_count_(centroid_count), stride_((this->columns_ + 3) / 4 * 4) {
        if (!this->rows_) {
            return;
        }
        const size_t centroid_bytes = this->centroid_count_ * this->stride_ * sizeof(float);
        if (centroid_bytes > this->device_.limits().storage_buffer_bytes) {
            throw std::runtime_error("Clustering centroid table exceeds the storage buffer limit");
        }
        this->tile_ = cluster_tile(this->device_, this->stride_);
        this->pipeline_ = make_cluster_pipeline(this->device_, this->stride_, this->tile_);
        this->uma_ = is_unified_memory_gpu(this->device_.info());
        auto cache = storage::TieredCache::current();
        size_t budget = this->device_.available_memory();
        if (this->uma_ && !cache->budget().is_unlimited()) {
            const uint64_t host_cap = std::max<uint64_t>(32ULL * 1024 * 1024, cache->budget().limit_bytes() / 2);
            budget = static_cast<size_t>(std::min<uint64_t>(budget, host_cap));
        }
        const size_t capped_max_batch = max_batch_rows
                                            ? std::min(max_batch_rows, MAX_CLUSTER_BATCH_ROWS)
                                            : MAX_CLUSTER_BATCH_ROWS;
        for (;;) {
            size_t batch_cap = capped_max_batch;
            for (;;) {
                this->schedule_ = cluster_schedule(
                    this->rows_, this->centroid_count_, this->stride_,
                    { this->device_.limits().storage_buffer_bytes, this->device_.limits().workgroup_count[0], budget },
                    batch_cap
                );
                if (!this->uma_) {
                    break;
                }
                // On UMA, Device + Upload + Readback + initial upload all share `budget`.
                const size_t total_batches = (this->rows_ + this->schedule_.batch_rows - 1) / this->schedule_.batch_rows;
                while (this->schedule_.cached_batches > 0 &&
                       this->steady_budget_bytes() + this->initial_upload_bytes() > budget) {
                    --this->schedule_.cached_batches;
                    if (this->schedule_.cached_batches < total_batches && this->schedule_.streaming_slots == 0) {
                        this->schedule_.streaming_slots = 1;
                    }
                }
                if (this->schedule_.streaming_slots == 2 &&
                    this->steady_budget_bytes() + this->initial_upload_bytes() > budget) {
                    this->schedule_.streaming_slots = 1;
                }
                if (this->steady_budget_bytes() + this->initial_upload_bytes() <= budget ||
                    this->schedule_.batch_rows <= 128) {
                    break;
                }
                batch_cap = std::max<size_t>(128, (this->schedule_.batch_rows / 2) / 128 * 128);
            }
            try {
                this->allocate();
                break;
            } catch (const gpu::AllocationFailure&) {
                this->clear();
                if (budget <= 32 * 1024 * 1024) {
                    throw;
                }
                budget = std::max<size_t>(32 * 1024 * 1024, budget / 2);
            }
        }
        this->submission_rows_ = this->schedule_.batch_rows;
        this->upload_cached_points();
        this->tune_pending_ = this->rows_ >= 1024 * 1024 && this->centroid_count_ >= 32768 && this->tile_ >= 32 &&
                              !this->cached_points_.empty();
        const auto batches = (this->rows_ + this->schedule_.batch_rows - 1) / this->schedule_.batch_rows;
        const auto concurrency = std::min<size_t>(this->ring_.size(), batches);
        utility::logger().info(
            "GPU cluster assignment initialized with batch ", (this->schedule_.batch_rows + 127) / 128, "*128*",
            batches, ", concurrency: ", concurrency, ", runs: ", (batches + concurrency - 1) / concurrency
        );
    }
    ~Impl() {
        // The task owns all in-flight resources, including on exception paths.
        drain_quietly(this->queue_);
    }
    void assign(
        const Eigen::Matrix<float, Eigen::Dynamic, Eigen::Dynamic, Eigen::RowMajor>& centroids,
        std::span<uint32_t> labels, const std::function<void(size_t)>& ready, size_t first
    ) try {
        if (this->rows_ == 0 || labels.empty()) {
            return;
        }
        const size_t active = static_cast<size_t>(centroids.rows());
        this->queue_.wait_cpu(this->fence_, this->centroid_value_);
        auto* packed = reinterpret_cast<float*>(this->centroid_upload_.mapped_data());
        auto* norms = reinterpret_cast<float*>(this->norm_upload_.mapped_data());
        for (size_t row = 0; row < active; ++row) {
            float norm = 0;
            for (size_t c = 0; c < this->columns_; ++c) {
                const auto value = centroids(static_cast<Eigen::Index>(row), static_cast<Eigen::Index>(c));
                packed[row * this->stride_ + c] = value;
                norm += static_cast<float>(value) * value;
            }
            std::fill(packed + row * this->stride_ + this->columns_, packed + (row + 1) * this->stride_, 0.0f);
            norms[row] = norm;
        }
        this->centroid_upload_.flush();
        this->norm_upload_.flush();
        if (active != this->recorded_centroids_) {
            this->record_centroids(active);
        }
        this->centroid_value_ = this->queue_.submit(this->centroid_command_, this->fence_);
        if (this->tune_pending_ && active == this->centroid_count_ && labels.size() == this->rows_) {
            this->tune();
        }
        std::deque<PendingSlice> pending;
        bool previous_wait_slow = false;
        auto retire = [&] {
            const auto entry = pending.front();
            pending.pop_front();
            const bool busy = this->fence_.completed_value() < entry.completion_value;
            const auto wait_start = std::chrono::steady_clock::now();
            if (busy) {
                this->queue_.wait_cpu(this->fence_, entry.completion_value);
                const auto finish = std::chrono::steady_clock::now();
                if (!pending.empty()) {
                    pending.front().gpu_start = std::max(pending.front().gpu_start, finish);
                }
                const double blocked = std::chrono::duration<double>(finish - wait_start).count();
                const double gpu_seconds = std::chrono::duration<double>(finish - entry.gpu_start).count();
                const double observed = std::max(blocked, gpu_seconds);
                if (blocked >= 1.0) {
                    this->limit_submission_rows(entry.count, observed, this->submission_rows_ / 4);
                    previous_wait_slow = false;
                } else if (previous_wait_slow && observed >= 0.5) {
                    this->limit_submission_rows(entry.count, observed, this->submission_rows_ / 2);
                    previous_wait_slow = false;
                } else {
                    previous_wait_slow = observed >= 0.5;
                }
            } else {
                previous_wait_slow = false;
            }
            const size_t output_offset = entry.start - first;
            this->ring_[entry.slot_index].readback.read_into(
                std::as_writable_bytes(labels.subspan(output_offset, entry.count)), 0
            );
            if (ready) {
                ready(output_offset + entry.count);
            }
        };
        auto slot_in_flight = [&](size_t slot_index) {
            return std::ranges::any_of(pending, [&](const PendingSlice& p) { return p.slot_index == slot_index; });
        };
        const size_t end = first + labels.size();
        size_t next_ring = 0;
        for (size_t start = first; start < end;) {
            // Fixed 2-slot ring keeps transfer/CPU packing ahead with <= 2 MiB host Readback RAM.
            if (pending.size() == this->ring_.size()) {
                retire();
            }
            const size_t batch = start / this->schedule_.batch_rows;
            const size_t offset = start % this->schedule_.batch_rows;
            const bool cached = batch < this->cached_points_.size();
            const size_t count = std::min({ end - start, this->schedule_.batch_rows - offset, this->submission_rows_ });
            const size_t slot_index =
                cached ? (next_ring++ % this->ring_.size())
                       : (this->schedule_.streaming_slots == 1 ? 0 : (next_ring++ % this->schedule_.streaming_slots));
            while (slot_in_flight(slot_index)) {
                retire();
            }
            auto& slot = this->ring_[slot_index];
            slot.command.reset();
            slot.command.begin();
            if (cached) {
                const std::array<gpu::BufferRange, 4> bindings { gpu::BufferRange { &this->cached_points_[batch] },
                    { &this->centroids_ }, { &this->norms_ }, { &slot.labels } };
                slot.active_table = this->device_.create_descriptor_table(this->pipeline_, bindings);
                dispatch_cluster(
                    slot.command, this->pipeline_, slot.active_table, static_cast<uint32_t>(count),
                    static_cast<uint32_t>(active), static_cast<uint32_t>(offset), 0u
                );
            } else {
                pack_cluster_points(slot.upload, this->points_, this->order_, start, count, this->stride_);
                slot.command.copy(slot.upload, slot.stream_points, count * this->stride_ * sizeof(float));
                dispatch_cluster(
                    slot.command, this->pipeline_, slot.stream_table, static_cast<uint32_t>(count),
                    static_cast<uint32_t>(active), 0u, 0u
                );
            }
            slot.command.copy(slot.labels, slot.readback, count * sizeof(uint32_t), 0, 0);
            slot.command.end();
            const auto submit_time = std::chrono::steady_clock::now();
            const auto value = this->queue_.submit(slot.command, this->fence_);
            pending.push_back({ slot_index, start, count, value, submit_time });
            start += count;
        }
        while (!pending.empty()) {
            retire();
        }
    } catch (...) {
        // Finish borrowed resources before propagating a task failure or retry.
        drain_quietly(this->queue_);
        throw;
    }

    size_t rows() const { return this->rows_; }

private:
    struct ExecSlot {
        gpu::Buffer labels, readback;
        gpu::Buffer stream_points, upload;
        gpu::DescriptorTable stream_table, active_table;
        gpu::CommandList command;
    };
    struct PendingSlice {
        size_t slot_index = 0;
        size_t start = 0;
        size_t count = 0;
        uint64_t completion_value = 0;
        std::chrono::steady_clock::time_point gpu_start {};
    };
    size_t ring_slots() const noexcept { return this->rows_ == 0 ? 0 : 2; }
    uint64_t initial_upload_bytes() const noexcept {
        return this->schedule_.cached_batches
                   ? static_cast<uint64_t>(this->schedule_.batch_rows) * this->stride_ * sizeof(float)
                   : 0;
    }
    uint64_t steady_budget_bytes() const noexcept {
        const uint64_t centroid_bytes = static_cast<uint64_t>(this->centroid_count_) * this->stride_ * sizeof(float);
        const uint64_t norm_bytes = static_cast<uint64_t>(this->centroid_count_) * sizeof(float);
        const uint64_t point_slot_bytes = static_cast<uint64_t>(this->schedule_.batch_rows) * this->stride_ * sizeof(float);
        const uint64_t label_slot_bytes = static_cast<uint64_t>(this->schedule_.batch_rows) * sizeof(uint32_t);
        const uint64_t ring_count = this->ring_slots();
        uint64_t host_bytes = centroid_bytes + norm_bytes + ring_count * label_slot_bytes +
                              this->schedule_.streaming_slots * point_slot_bytes;
        if (this->uma_) {
            host_bytes += centroid_bytes + norm_bytes +
                          (this->schedule_.cached_batches + this->schedule_.streaming_slots) * point_slot_bytes +
                          ring_count * label_slot_bytes;
        }
        return host_bytes;
    }
    void limit_submission_rows(size_t sample_rows, double sample_seconds, size_t min_rows = 128) {
        const size_t next = lloyd_submission_rows(this->submission_rows_, sample_rows, sample_seconds, min_rows);
        if (next < this->submission_rows_) {
            utility::logger().info(
                "Lloyd GPU submission reduced from ", this->submission_rows_, " to ", next, " rows (", sample_rows,
                " rows in ", utility::fixed(static_cast<float>(sample_seconds * 1000), 1), " ms)"
            );
            this->submission_rows_ = next;
        }
    }
    void tune() {
        // Large jobs amortize a bounded sample of existing shader variants.
        // Shared-memory capacity alone does not predict kernel throughput.
        // Use resident points and the first real centroids; discard sample labels.
        std::array<gpu::ComputePipeline, 2> alternatives {
            make_cluster_pipeline(this->device_, this->stride_, this->tile_ / 2),
            make_cluster_pipeline(this->device_, this->stride_, this->tile_ / 4)
        };
        const std::array<gpu::BufferRange, 4> sample_bindings { gpu::BufferRange { &this->cached_points_.front() },
            { &this->centroids_ }, { &this->norms_ }, { &this->ring_.front().labels } };
        std::array<gpu::DescriptorTable, 3> sample_tables {
            this->device_.create_descriptor_table(this->pipeline_, sample_bindings),
            this->device_.create_descriptor_table(alternatives[0], sample_bindings),
            this->device_.create_descriptor_table(alternatives[1], sample_bindings)
        };
        std::array<double, 3> durations;
        durations.fill(std::numeric_limits<double>::infinity());
        auto commands = this->device_.create_commands();
        const uint32_t count = static_cast<uint32_t>(
            std::min({ this->schedule_.batch_rows, this->rows_ / 32, static_cast<size_t>(131072) })
        );
        for (size_t pass = 0; pass < 3; ++pass) {
            // Warm the three kernels on 128 workgroups. Only the two full-size timed passes choose the tile and row limit.
            const auto sample_rows = pass ? count : std::min(count, 16384u);
            for (size_t i = 0; i < durations.size(); ++i) {
                const size_t option = pass % 2 ? durations.size() - i - 1 : i;
                commands.reset();
                commands.begin();
                dispatch_cluster(
                    commands, option ? alternatives[option - 1] : this->pipeline_, sample_tables[option], sample_rows,
                    static_cast<uint32_t>(this->centroid_count_)
                );
                commands.end();
                const auto start = std::chrono::steady_clock::now();
                try {
                    const auto value = this->queue_.submit(commands, this->fence_);
                    this->queue_.wait_cpu(this->fence_, value);
                } catch (...) {
                    // Retire borrowed commands/pipelines before local owners unwind.
                    drain_quietly(this->queue_);
                    throw;
                }
                const auto elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
                if (pass) {
                    durations[option] = std::min(durations[option], elapsed);
                }
            }
        }
        commands.reset();
        const size_t best =
            static_cast<size_t>(std::min_element(durations.begin(), durations.end()) - durations.begin());
        // Retain the original choice when the difference is within timing noise.
        const size_t selected = best && durations[best] < durations[0] * 0.95 ? best : 0;
        if (selected) {
            this->pipeline_ = std::move(alternatives[selected - 1]);
            this->tile_ >>= selected;
            for (auto& slot : this->ring_) {
                if (slot.stream_points) {
                    const std::array<gpu::BufferRange, 4> bindings { gpu::BufferRange { &slot.stream_points },
                        { &this->centroids_ }, { &this->norms_ }, { &slot.labels } };
                    slot.stream_table = this->device_.create_descriptor_table(this->pipeline_, bindings);
                }
            }
        }
        this->limit_submission_rows(count, durations[selected]);
        this->tune_pending_ = false;
        utility::logger().info(
            "GPU cluster assignment tile selected: ", this->tile_, " (sample rows=", count,
            ", variant ms=", utility::fixed(static_cast<float>(durations[0] * 1000), 3), '/',
            utility::fixed(static_cast<float>(durations[1] * 1000), 3), '/',
            utility::fixed(static_cast<float>(durations[2] * 1000), 3), ')'
        );
    }
    gpu::Buffer buffer(size_t bytes, gpu::BufferMemory memory = gpu::BufferMemory::Device) {
        return this->device_.create_buffer(bytes, memory, memory == gpu::BufferMemory::Device);
    }
    void allocate() {
        using enum gpu::BufferMemory;
        this->host_reservation_ = storage::TieredCache::current()->budget().reserve_compute(
            this->steady_budget_bytes() + this->initial_upload_bytes()
        );
        this->centroids_ = this->buffer(this->centroid_count_ * this->stride_ * sizeof(float));
        this->norms_ = this->buffer(this->centroid_count_ * sizeof(float));
        this->centroid_upload_ = this->buffer(this->centroids_.size(), Upload);
        this->norm_upload_ = this->buffer(this->norms_.size(), Upload);

        const size_t point_bytes = this->schedule_.batch_rows * this->stride_ * sizeof(float);
        const size_t label_bytes = this->schedule_.batch_rows * sizeof(uint32_t);
        this->cached_points_.reserve(this->schedule_.cached_batches);
        for (size_t i = 0; i < this->schedule_.cached_batches; ++i) {
            this->cached_points_.push_back(this->buffer(point_bytes));
        }

        const size_t ring_count = this->ring_slots();
        this->ring_.resize(ring_count);
        for (size_t i = 0; i < ring_count; ++i) {
            auto& slot = this->ring_[i];
            slot.labels = this->buffer(label_bytes);
            slot.readback = this->buffer(label_bytes, Readback);
            slot.command = this->device_.create_commands();
            if (i < this->schedule_.streaming_slots) {
                slot.stream_points = this->buffer(point_bytes);
                slot.upload = this->buffer(point_bytes, Upload);
                const std::array<gpu::BufferRange, 4> bindings { gpu::BufferRange { &slot.stream_points },
                    { &this->centroids_ }, { &this->norms_ }, { &slot.labels } };
                slot.stream_table = this->device_.create_descriptor_table(this->pipeline_, bindings);
            }
        }
        this->centroid_command_ = this->device_.create_commands();
        if (!this->cached_points_.empty()) {
            this->initial_upload_ = this->buffer(point_bytes, Upload);
        }
    }
    void clear() {
        this->cached_points_.clear();
        this->ring_.clear();
        this->centroid_command_ = {};
        this->centroids_ = {};
        this->norms_ = {};
        this->centroid_upload_ = {};
        this->norm_upload_ = {};
        this->initial_upload_ = {};
        this->host_reservation_.release();
    }
    void upload_cached_points() {
        if (this->cached_points_.empty()) {
            return;
        }
        gpu::Buffer upload_alt;
        storage::ScopedReservation alt_reservation;
        const auto cache = storage::TieredCache::current();
        const bool allow_alt =
            this->cached_points_.size() > 1 && !this->uma_ &&
            (!cache || cache->budget().is_unlimited() ||
             cache->budget().headroom_bytes() >= this->initial_upload_.size());
        if (allow_alt) {
            try {
                if (cache) {
                    alt_reservation = cache->budget().reserve_compute(this->initial_upload_.size());
                }
                upload_alt = this->device_.create_buffer(this->initial_upload_.size(), gpu::BufferMemory::Upload, true);
            } catch (const gpu::AllocationFailure&) {
                alt_reservation.release();
            }
        }
        auto command = this->device_.create_commands();
        auto previous = upload_alt ? this->device_.create_commands() : gpu::CommandList {};
        uint64_t pending = 0;
        try {
            for (size_t batch = 0; batch < this->cached_points_.size(); ++batch) {
                const size_t count =
                    std::min(this->schedule_.batch_rows, this->rows_ - batch * this->schedule_.batch_rows);
                pack_cluster_points(
                    this->initial_upload_, this->points_, this->order_, batch * this->schedule_.batch_rows, count,
                    this->stride_
                );
                command.begin();
                command.copy(
                    this->initial_upload_, this->cached_points_[batch], count * this->stride_ * sizeof(float)
                );
                command.end();
                const auto value = this->queue_.submit(command, this->fence_);
                if (upload_alt) {
                    if (pending) {
                        this->queue_.wait_cpu(this->fence_, pending);
                        previous.reset();
                    }
                    pending = value;
                    std::swap(command, previous);
                    std::swap(this->initial_upload_, upload_alt);
                } else {
                    this->queue_.wait_cpu(this->fence_, value);
                    command.reset();
                }
            }
            if (pending) {
                this->queue_.wait_cpu(this->fence_, pending);
            }
        } catch (...) {
            // Constructor failure must finish borrowed local recordings and staging buffers.
            drain_quietly(this->queue_);
            throw;
        }
        this->initial_upload_ = {};
        this->host_reservation_.shrink_to(this->steady_budget_bytes());
    }
    void record_centroids(size_t active) {
        this->centroid_command_.reset();
        this->centroid_command_.begin();
        this->centroid_command_.copy(this->centroid_upload_, this->centroids_, active * this->stride_ * sizeof(float));
        this->centroid_command_.copy(this->norm_upload_, this->norms_, active * sizeof(float));
        this->centroid_command_.end();
        this->recorded_centroids_ = active;
    }
    gpu::ComputeDevice device_;
    gpu::Queue& queue_ { this->device_.default_queue() };
    gpu::Fence fence_ { this->device_.create_fence() };
    uint64_t centroid_value_ = 0;
    FeatureView points_;
    std::span<const uint32_t> order_;
    size_t recorded_centroids_ = 0;
    size_t submission_rows_ = 0;
    size_t columns_, rows_, centroid_count_, stride_;
    size_t tile_ = 128;
    bool tune_pending_ = false;
    bool uma_ = false;
    ClusterSchedule schedule_ {};
    storage::ScopedReservation host_reservation_;
    gpu::ComputePipeline pipeline_;
    gpu::Buffer centroids_, norms_, centroid_upload_, norm_upload_, initial_upload_;
    std::vector<gpu::Buffer> cached_points_;
    std::vector<ExecSlot> ring_;
    gpu::CommandList centroid_command_;
};
ClusterSession::ClusterSession(
    FeatureView points, size_t centroid_count, size_t max_batch_rows, std::span<const uint32_t> order
)
    : impl_(std::make_unique<Impl>(points, centroid_count, max_batch_rows, order)) {}
ClusterSession::~ClusterSession() = default;
std::vector<uint32_t> ClusterSession::assign(
    const Eigen::Matrix<float, Eigen::Dynamic, Eigen::Dynamic, Eigen::RowMajor>& centroids
) {
    std::vector<uint32_t> labels(this->impl_->rows());
    this->assign(centroids, labels);
    return labels;
}
void ClusterSession::assign(
    const Eigen::Matrix<float, Eigen::Dynamic, Eigen::Dynamic, Eigen::RowMajor>& centroids, std::span<uint32_t> labels,
    const std::function<void(size_t)>& ready, size_t first
) {
    this->impl_->assign(centroids, labels, ready, first);
}
} // namespace splat_transform::spatial
