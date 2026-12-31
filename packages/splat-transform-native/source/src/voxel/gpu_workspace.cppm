export module splat_transform.voxel.gpu_workspace;

import std;
import splat_transform.third_party.unordered_dense;
import splat_transform.utility;
import splat_transform.storage;
import splat_transform.gpu;

namespace splat_transform::voxel {
inline constexpr size_t STREAM_UPLOAD_CHUNK_BYTES = 16ULL * 1024 * 1024;
inline constexpr size_t STREAM_READBACK_CHUNK_BYTES = 32ULL * 1024 * 1024;

struct DrainGuard {
    gpu::Queue& queue;
    const gpu::Fence& fence;
    uint64_t& last_value;

    ~DrainGuard() noexcept {
        if (this->last_value != 0) {
            try {
                this->queue.wait_cpu(this->fence, this->last_value);
            } catch (...) {
                gpu::drain_quietly(this->queue);
            }
        }
    }
};

export struct BufferData {
    std::span<const std::byte> bytes;
    size_t size = 0;
    std::span<std::byte> output {};
    // Preserve this slot only if its contents are already current. Allocation
    // growth falls back to uploading bytes (or clearing when requested).
    bool reuse = false;
    bool clear = true;
};

export struct ComputeStage {
    gpu::ComputeShader shader;
    std::vector<uint32_t> bindings;
    std::span<const std::byte> push;
    std::array<uint32_t, 3> groups {};
};

export struct StreamSlotBinding {
    size_t size = 0;
    bool clear = false;
};

// Synchronous sequences and bounded-staging streaming dispatches reuse one shared
// pipeline cache, device buffer pool, and MemoryBudget reservation.
// Shader bytecode must remain immutable and alive for the workspace lifetime.
export class GpuWorkspace {
public:
    explicit GpuWorkspace(gpu::ComputeDevice device = {})
        : device_(device), uma_(device.info().unified_memory) {}
    GpuWorkspace(const GpuWorkspace&) = delete;
    GpuWorkspace& operator=(const GpuWorkspace&) = delete;
    GpuWorkspace(GpuWorkspace&&) noexcept = default;
    GpuWorkspace& operator=(GpuWorkspace&&) noexcept = default;
    const gpu::ComputeDevice& device() const noexcept { return this->device_; }
    bool is_uma() const noexcept { return this->uma_; }

    void execute(
        const gpu::ComputeShader& shader, const std::vector<BufferData>& bindings, std::span<const std::byte> push,
        std::array<uint32_t, 3> groups
    ) {
        std::vector<uint32_t> slots(bindings.size());
        std::ranges::iota(slots, 0u);
        this->execute_chain(bindings, { { shader, std::move(slots), push, groups } });
    }

    void execute_chain(const std::vector<BufferData>& bindings, const std::vector<ComputeStage>& stages) {
        if (stages.empty()) {
            return;
        }
        std::vector<uint64_t> pipeline_keys;
        pipeline_keys.reserve(stages.size());
        for (const auto& stage : stages) {
            pipeline_keys.push_back(this->ensure_pipeline(stage.shader));
        }
        this->ensure_slot_count(bindings.size());
        // Proactively evict L1 pages before allocating/growing host staging or UMA buffers.
        uint64_t planned_bytes = this->accounted_bytes();
        for (size_t i = 0; i < bindings.size(); ++i) {
            const auto& binding = bindings[i];
            const size_t size = std::max<size_t>(4, std::max(binding.bytes.size(), binding.size));
            if (this->uma_ && (!this->storage_[i] || this->storage_[i].size() < size)) {
                planned_bytes += size - (this->storage_[i] ? this->storage_[i].size() : 0);
            }
            if (!binding.bytes.empty() && (!this->uploads_[i] || this->uploads_[i].size() < binding.bytes.size())) {
                planned_bytes += binding.bytes.size() - (this->uploads_[i] ? this->uploads_[i].size() : 0);
            }
            if (!binding.output.empty() &&
                (!this->downloads_[i] || this->downloads_[i].size() < binding.output.size())) {
                planned_bytes += binding.output.size() - (this->downloads_[i] ? this->downloads_[i].size() : 0);
            }
        }
        if (planned_bytes > this->reservation_.bytes()) {
            this->reservation_.release();
            this->reservation_ = storage::TieredCache::current()->budget().reserve_compute(planned_bytes);
        }
        // The task owns every table until this chain has completed.
        std::vector<gpu::DescriptorTable> tables;
        tables.reserve(stages.size());
        auto commands = this->device_.create_commands();
        commands.begin();
        std::vector<gpu::BufferRange> ranges;
        for (size_t i = 0; i < bindings.size(); ++i) {
            const auto& binding = bindings[i];
            const size_t size = std::max<size_t>(4, std::max(binding.bytes.size(), binding.size));
            const bool reallocated = this->ensure_buffer(this->storage_[i], size, gpu::BufferMemory::Device);
            if (!binding.reuse || reallocated) {
                if (!binding.bytes.empty()) {
                    this->ensure_buffer(this->uploads_[i], binding.bytes.size(), gpu::BufferMemory::Upload);
                    this->uploads_[i].upload(binding.bytes);
                    commands.copy(this->uploads_[i], this->storage_[i], binding.bytes.size());
                } else if (binding.clear) {
                    commands.fill(this->storage_[i], 0, size);
                }
            }
            ranges.push_back({ &this->storage_[i], 0, size });
        }
        for (size_t i = 0; i < stages.size(); ++i) {
            const auto& pipe = this->pipelines_.at(pipeline_keys[i]);
            std::vector<gpu::BufferRange> buffers;
            buffers.reserve(stages[i].bindings.size());
            for (const auto slot : stages[i].bindings) {
                buffers.push_back(ranges[slot]);
            }
            tables.push_back(this->device_.create_descriptor_table(pipe, buffers));
            commands.bind_pipeline(pipe);
            commands.bind_descriptor_table(tables.back());
            commands.push_constants(stages[i].push);
            commands.dispatch(stages[i].groups);
        }
        for (size_t i = 0; i < bindings.size(); ++i) {
            if (!bindings[i].output.empty()) {
                this->ensure_buffer(this->downloads_[i], bindings[i].output.size(), gpu::BufferMemory::Readback);
                commands.copy(this->storage_[i], this->downloads_[i], bindings[i].output.size());
            }
        }
        this->sync_reservation();
        commands.end();
        this->submit_and_wait(commands);
        for (size_t i = 0; i < bindings.size(); ++i) {
            if (!bindings[i].output.empty()) {
                this->downloads_[i].read_into(bindings[i].output);
            }
        }
    }

    // Bounded double-buffered upload/readback helpers for full-cloud single-dispatch paths.
    void upload_bytes(size_t slot, std::span<const std::byte> data) {
        size_t offset = 0;
        this->upload_streamed(slot, data.size(), [&](std::byte* dst, size_t max_bytes) -> size_t {
            const size_t take = std::min(max_bytes, data.size() - offset);
            if (take > 0) {
                std::memcpy(dst, data.data() + offset, take);
                offset += take;
            }
            return take;
        });
    }

    void upload_streamed(
        size_t slot, size_t total_bytes, std::move_only_function<size_t(std::byte*, size_t)> fill_chunk
    ) {
        this->ensure_slot_count(slot + 1);
        this->ensure_buffer(this->storage_[slot], total_bytes, gpu::BufferMemory::Device);
        if (total_bytes == 0) {
            return;
        }
        if (total_bytes <= STREAM_UPLOAD_CHUNK_BYTES) {
            this->ensure_buffer(this->stream_uploads_[0], total_bytes, gpu::BufferMemory::Upload);
            std::byte* out = this->stream_uploads_[0].mapped_data();
            size_t filled = 0;
            while (filled < total_bytes) {
                const size_t take = fill_chunk(out + filled, total_bytes - filled);
                if (take == 0) {
                    break;
                }
                filled += take;
            }
            this->stream_uploads_[0].flush();
            auto cmd = this->device_.create_commands();
            cmd.begin();
            cmd.copy(this->stream_uploads_[0], this->storage_[slot], filled, 0, 0);
            cmd.end();
            this->submit_and_wait(cmd);
            return;
        }
        this->ensure_buffer(this->stream_uploads_[0], STREAM_UPLOAD_CHUNK_BYTES, gpu::BufferMemory::Upload);
        this->ensure_buffer(this->stream_uploads_[1], STREAM_UPLOAD_CHUNK_BYTES, gpu::BufferMemory::Upload);
        std::array<gpu::CommandList, 2> cmds { this->device_.create_commands(), this->device_.create_commands() };
        auto fence = this->device_.create_fence();
        auto& queue = this->device_.default_queue();
        std::array<uint64_t, 2> in_flight { 0, 0 };
        uint64_t last_submitted = 0;
        DrainGuard drain { queue, fence, last_submitted };
        size_t dst_offset = 0;
        size_t chunk_idx = 0;
        while (dst_offset < total_bytes) {
            const size_t buf_slot = chunk_idx & 1;
            if (in_flight[buf_slot] != 0) {
                queue.wait_cpu(fence, in_flight[buf_slot]);
                cmds[buf_slot].reset();
                in_flight[buf_slot] = 0;
            }
            const size_t max_take = std::min(STREAM_UPLOAD_CHUNK_BYTES, total_bytes - dst_offset);
            const size_t take = fill_chunk(this->stream_uploads_[buf_slot].mapped_data(), max_take);
            if (take == 0) {
                break;
            }
            this->stream_uploads_[buf_slot].flush();
            cmds[buf_slot].begin();
            cmds[buf_slot].copy(this->stream_uploads_[buf_slot], this->storage_[slot], take, 0, dst_offset);
            cmds[buf_slot].end();
            last_submitted = queue.submit(cmds[buf_slot], fence);
            in_flight[buf_slot] = last_submitted;
            dst_offset += take;
            ++chunk_idx;
        }
        if (last_submitted != 0) {
            queue.wait_cpu(fence, last_submitted);
            last_submitted = 0;
        }
    }

    void dispatch(
        const gpu::ComputeShader& shader, std::span<const StreamSlotBinding> slots, std::span<const std::byte> push,
        std::array<uint32_t, 3> groups, std::optional<size_t> readback_slot = std::nullopt,
        std::span<std::byte> readback_output = {}
    ) {
        const auto& pipe = this->pipelines_.at(this->ensure_pipeline(shader));
        this->ensure_slot_count(slots.size());
        std::vector<gpu::BufferRange> ranges;
        ranges.reserve(slots.size());
        for (size_t i = 0; i < slots.size(); ++i) {
            const size_t size = std::max<size_t>(4, slots[i].size);
            this->ensure_buffer(this->storage_[i], size, gpu::BufferMemory::Device);
            ranges.push_back({ &this->storage_[i], 0, size });
        }
        const bool inline_readback = readback_slot.has_value() && !readback_output.empty() &&
                                     readback_output.size() <= STREAM_READBACK_CHUNK_BYTES;
        if (inline_readback) {
            this->ensure_buffer(this->stream_readback_, readback_output.size(), gpu::BufferMemory::Readback);
        }
        auto table = this->device_.create_descriptor_table(pipe, ranges);
        auto cmd = this->device_.create_commands();
        cmd.begin();
        for (size_t i = 0; i < slots.size(); ++i) {
            if (slots[i].clear) {
                cmd.fill(this->storage_[i], 0, ranges[i].size);
            }
        }
        cmd.bind_pipeline(pipe);
        cmd.bind_descriptor_table(table);
        cmd.push_constants(push);
        cmd.dispatch(groups);
        if (inline_readback) {
            cmd.copy(this->storage_[*readback_slot], this->stream_readback_, readback_output.size(), 0, 0);
        }
        cmd.end();
        this->submit_and_wait(cmd);
        if (inline_readback) {
            this->stream_readback_.read_into(readback_output);
        } else if (readback_slot.has_value() && !readback_output.empty()) {
            this->download_bytes(*readback_slot, readback_output);
        }
    }

    // Release oversized temporary staging/storage slots once an operation finishes.
    void trim(size_t max_retained_bytes = 32 * 1024 * 1024) {
        size_t total = 0;
        for (size_t i = 0; i < this->storage_.size(); ++i) {
            if (this->storage_[i]) {
                total += this->storage_[i].size();
            }
            if (this->uploads_[i]) {
                total += this->uploads_[i].size();
            }
            if (this->downloads_[i]) {
                total += this->downloads_[i].size();
            }
        }
        for (const auto& buf : this->stream_uploads_) {
            if (buf) {
                total += buf.size();
            }
        }
        if (this->stream_readback_) {
            total += this->stream_readback_.size();
        }
        if (total <= max_retained_bytes) {
            return;
        }
        for (size_t i = 0; i < this->storage_.size(); ++i) {
            this->storage_[i] = {};
            this->uploads_[i] = {};
            this->downloads_[i] = {};
        }
        for (auto& buf : this->stream_uploads_) {
            buf = {};
        }
        this->stream_readback_ = {};
        this->reservation_.release();
    }

private:
    uint64_t ensure_pipeline(const gpu::ComputeShader& shader) {
        const auto key = gpu::pipeline_hash(shader);
        if (!this->pipelines_.contains(key)) {
            this->pipelines_.emplace(key, this->device_.create_pipeline(shader));
        }
        return key;
    }

    void ensure_slot_count(size_t count) {
        if (this->storage_.size() < count) {
            this->storage_.resize(count);
            this->uploads_.resize(count);
            this->downloads_.resize(count);
        }
    }

    bool ensure_buffer(gpu::Buffer& buffer, size_t size, gpu::BufferMemory memory) {
        size = std::max<size_t>(4, size);
        if (buffer && buffer.size() >= size) {
            return false;
        }
        const bool accounted = (memory != gpu::BufferMemory::Device) || this->uma_;
        if (buffer) {
            buffer = {};
            if (accounted) {
                this->sync_reservation();
            }
        }
        if (accounted) {
            const uint64_t planned = this->accounted_bytes() + size;
            if (planned > this->reservation_.bytes()) {
                this->reservation_.release();
                this->reservation_ = storage::TieredCache::current()->budget().reserve_compute(planned);
            }
        }
        try {
            buffer = this->device_.create_buffer(size, memory);
        } catch (...) {
            if (accounted) {
                this->sync_reservation();
            }
            throw;
        }
        if (accounted) {
            this->sync_reservation();
        }
        return true;
    }

    void submit_and_wait(gpu::CommandList& cmd) {
        auto& queue = this->device_.default_queue();
        auto fence = this->device_.create_fence();
        const auto value = queue.submit(cmd, fence);
        try {
            queue.wait_cpu(fence, value);
        } catch (...) {
            // Keep local command list and fence alive during error cleanup.
            gpu::drain_quietly(queue);
            throw;
        }
    }

    void download_bytes(size_t slot, std::span<std::byte> output) {
        if (output.empty()) {
            return;
        }
        const size_t chunk_cap = std::min(output.size(), STREAM_READBACK_CHUNK_BYTES);
        this->ensure_buffer(this->stream_readback_, chunk_cap, gpu::BufferMemory::Readback);
        auto cmd = this->device_.create_commands();
        for (size_t offset = 0; offset < output.size(); offset += chunk_cap) {
            const size_t take = std::min(chunk_cap, output.size() - offset);
            if (offset > 0) {
                cmd.reset();
            }
            cmd.begin();
            cmd.copy(this->storage_[slot], this->stream_readback_, take, offset, 0);
            cmd.end();
            this->submit_and_wait(cmd);
            this->stream_readback_.read_into(output.subspan(offset, take));
        }
    }

    uint64_t accounted_bytes() const noexcept {
        uint64_t bytes = 0;
        for (size_t i = 0; i < this->storage_.size(); ++i) {
            if (this->uploads_[i]) {
                bytes += this->uploads_[i].size();
            }
            if (this->downloads_[i]) {
                bytes += this->downloads_[i].size();
            }
            if (this->uma_ && this->storage_[i]) {
                bytes += this->storage_[i].size();
            }
        }
        for (const auto& buf : this->stream_uploads_) {
            if (buf) {
                bytes += buf.size();
            }
        }
        if (this->stream_readback_) {
            bytes += this->stream_readback_.size();
        }
        return bytes;
    }

    void sync_reservation() {
        const uint64_t total = this->accounted_bytes();
        if (total <= this->reservation_.bytes()) {
            this->reservation_.shrink_to(total);
            return;
        }
        this->reservation_.release();
        this->reservation_ = storage::TieredCache::current()->budget().reserve_compute(total);
    }

    gpu::ComputeDevice device_;
    bool uma_ = false;
    storage::ScopedReservation reservation_;
    ankerl::unordered_dense::map<uint64_t, gpu::ComputePipeline> pipelines_;
    std::vector<gpu::Buffer> storage_, uploads_, downloads_;
    std::array<gpu::Buffer, 2> stream_uploads_;
    gpu::Buffer stream_readback_;
};
} // namespace splat_transform::voxel
