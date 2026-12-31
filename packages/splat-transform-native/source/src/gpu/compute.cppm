module;
#include <xxhash.h>

export module splat_transform.gpu.compute;

import std;
import splat_transform.utility;
import splat_transform.gpu.backend;
#ifdef SPLAT_TRANSFORM_BACKEND_D3D12
import splat_transform.gpu.d3d12;
#endif
#ifdef SPLAT_TRANSFORM_BACKEND_VULKAN
import splat_transform.gpu.vulkan;
#endif

namespace splat_transform::gpu {

enum class RecordingState {
    Reset,
    Recording,
    Executable
};

void require_aligned(size_t value, size_t alignment, const char* message) {
    if (alignment && value % alignment != 0) {
        throw std::invalid_argument(message);
    }
}

void require_bounds(size_t offset, size_t size, size_t capacity, const char* message) {
    if (offset > capacity || size > capacity - offset) {
        throw std::out_of_range(message);
    }
}

size_t resolve_range(size_t offset, size_t size, size_t capacity, const char* message) {
    if (offset > capacity) {
        throw std::out_of_range(message);
    }
    const size_t bytes = size ? size : capacity - offset;
    require_bounds(offset, bytes, capacity, message);
    return bytes;
}

bool ranges_overlap(size_t offset_a, size_t size_a, size_t offset_b, size_t size_b) noexcept {
    return size_a && size_b && offset_a < offset_b + size_b && offset_b < offset_a + size_a;
}

void require_positive_group_size(uint32_t group_size) {
    if (!group_size) {
        throw std::invalid_argument("Workgroup size must be positive");
    }
}

export class CommandList;
export class Queue;
export class ComputeDevice;

// Move-only owners. The caller keeps the DeviceGuard and referenced resources
// alive until GPU use completes; bindings and commands never retain resources.
// Host access requires completion of any commands using this buffer.
export class Buffer {
public:
    Buffer() = default;
    ~Buffer() = default;
    Buffer(Buffer&&) noexcept = default;
    Buffer& operator=(Buffer&&) noexcept = default;
    Buffer(const Buffer&) = delete;
    Buffer& operator=(const Buffer&) = delete;

    explicit operator bool() const noexcept { return static_cast<bool>(this->resource_); }
    size_t size() const noexcept { return this->resource_ ? this->size_ : 0; }

    std::byte* mapped_data() const noexcept {
        if (!this->resource_ || this->memory_ == BufferMemory::Device) {
            return nullptr;
        }
        return this->resource_->mapped_data();
    }

    void flush() const {
        if (!this->resource_ || this->memory_ != BufferMemory::Upload) {
            throw std::logic_error("Buffer flush requires an upload buffer");
        }
        this->resource_->flush();
    }

    void upload(std::span<const std::byte> data) const {
        if (!this->resource_ || this->memory_ != BufferMemory::Upload) {
            throw std::logic_error("Buffer upload requires an upload buffer");
        }
        const size_t bytes = std::min(data.size(), this->size());
        if (bytes) {
            std::memcpy(this->resource_->mapped_data(), data.data(), bytes);
            this->resource_->flush();
        }
    }

    void read_into(std::span<std::byte> output, size_t offset = 0) const {
        if (!this->resource_ || this->memory_ != BufferMemory::Readback) {
            throw std::logic_error("Buffer readback requires a readback buffer");
        }
        const size_t capacity = this->size();
        const size_t bytes = std::min(output.size(), capacity - std::min(offset, capacity));
        if (bytes) {
            this->resource_->invalidate();
            std::memcpy(output.data(), this->resource_->mapped_data() + offset, bytes);
        }
    }

private:
    friend class ComputeDevice;
    friend class CommandList;
    size_t size_ = 0;
    BufferMemory memory_ = BufferMemory::Device;
    std::unique_ptr<backend::BackendBuffer> resource_;
};

export class ComputePipeline {
public:
    ComputePipeline() = default;
    ~ComputePipeline() = default;
    ComputePipeline(ComputePipeline&&) noexcept = default;
    ComputePipeline& operator=(ComputePipeline&&) noexcept = default;
    ComputePipeline(const ComputePipeline&) = delete;
    ComputePipeline& operator=(const ComputePipeline&) = delete;
    explicit operator bool() const noexcept { return static_cast<bool>(this->resource_); }

private:
    friend class ComputeDevice;
    friend class CommandList;
    std::vector<BufferAccess> bindings_;
    uint32_t push_constant_bytes_ = 0;
    std::unique_ptr<backend::BackendPipeline> resource_;
};

export struct BufferRange {
    const Buffer* buffer = nullptr;
    size_t offset = 0;
    // Zero binds the remainder of the buffer.
    size_t size = 0;
};

// Immutable buffer bindings that borrow their resources and creating device.
// Reuse with pipelines declaring the same ordered BufferAccess layout.
// Overlapping ranges of one buffer cannot mix Read and ReadWrite in one table.
// Updating buffer contents does not require a new table; changing a range does.
export class DescriptorTable {
public:
    DescriptorTable() = default;
    ~DescriptorTable() = default;
    DescriptorTable(DescriptorTable&&) noexcept = default;
    DescriptorTable& operator=(DescriptorTable&&) noexcept = default;
    DescriptorTable(const DescriptorTable&) = delete;
    DescriptorTable& operator=(const DescriptorTable&) = delete;
    explicit operator bool() const noexcept { return static_cast<bool>(this->resource_); }

private:
    friend class ComputeDevice;
    friend class CommandList;
    std::vector<BufferAccess> bindings_;
    std::unique_ptr<backend::BackendDescriptorTable> resource_;
};

// Records compute/transfer commands with borrowed resource references.
// Observe completion with wait_cpu()/completed_value() before resetting or
// destroying submitted commands, their fence, or any referenced resources.
// begin() requires a new or explicitly reset list; reset() discards recording
// state and resource bindings without submitting or waiting for GPU work.
export class CommandList {
public:
    CommandList() = default;
    ~CommandList() = default;
    CommandList(CommandList&&) noexcept = default;
    CommandList& operator=(CommandList&&) noexcept = default;
    CommandList(const CommandList&) = delete;
    CommandList& operator=(const CommandList&) = delete;

    void reset() {
        if (!this->resource_) {
            throw std::logic_error("Cannot reset an uninitialized command list");
        }
        this->resource_->reset();
        this->state_ = RecordingState::Reset;
        this->clear_bindings();
    }

    void begin() {
        if (!this->resource_ || this->state_ != RecordingState::Reset) {
            throw std::logic_error("CommandList::begin() requires a new or explicitly reset command list");
        }
        this->resource_->begin();
        this->state_ = RecordingState::Recording;
        this->clear_bindings();
    }

    void copy(
        const Buffer& source, const Buffer& destination, size_t size, size_t source_offset = 0,
        size_t destination_offset = 0
    ) {
        if (!this->resource_ || this->state_ != RecordingState::Recording) {
            throw std::logic_error("CommandList::copy() requires an active recording");
        }
        if (!source.resource_ || !destination.resource_) {
            throw std::invalid_argument("CommandList::copy() requires valid source and destination buffers");
        }
        if (source.memory_ == BufferMemory::Readback || destination.memory_ == BufferMemory::Upload) {
            throw std::invalid_argument("Invalid buffer memory direction for CommandList::copy()");
        }
        require_bounds(source_offset, size, source.size_, "CommandList::copy() source range out of bounds");
        require_bounds(
            destination_offset, size, destination.size_, "CommandList::copy() destination range out of bounds"
        );
        if (source.resource_.get() == destination.resource_.get() &&
            ranges_overlap(source_offset, size, destination_offset, size)) {
            throw std::invalid_argument("CommandList::copy() cannot copy overlapping ranges of the same buffer");
        }
        if (!size) {
            return;
        }
        this->resource_->copy(
            { source.resource_.get(), source_offset, size }, { destination.resource_.get(), destination_offset, size }
        );
    }

    // Fills a 4-byte-aligned range of a device storage buffer with value. Size 0 fills to the end.
    void fill(const Buffer& buffer, uint32_t value = 0, size_t size = 0, size_t offset = 0) {
        if (!this->resource_ || this->state_ != RecordingState::Recording) {
            throw std::logic_error("CommandList::fill() requires an active recording");
        }
        if (!buffer.resource_ || buffer.memory_ != BufferMemory::Device) {
            throw std::invalid_argument("CommandList::fill() requires a device buffer");
        }
        const size_t bytes = resolve_range(offset, size, buffer.size_, "CommandList::fill() range out of bounds");
        require_aligned(offset, 4, "CommandList::fill() offset must be 4-byte aligned");
        require_aligned(bytes, 4, "CommandList::fill() size must be 4-byte aligned");
        if (!bytes) {
            return;
        }
        this->resource_->fill({ buffer.resource_.get(), offset, bytes }, value);
    }

    // Bind the new pipeline's descriptor table and push constants before dispatch.
    void bind_pipeline(const ComputePipeline& pipeline) {
        if (!this->resource_ || this->state_ != RecordingState::Recording) {
            throw std::logic_error("CommandList::bind_pipeline() requires an active recording");
        }
        if (!pipeline.resource_) {
            throw std::invalid_argument("CommandList::bind_pipeline() requires a valid pipeline");
        }
        this->resource_->bind_pipeline(*pipeline.resource_);
        this->pipeline_bound_ = true;
        this->pipeline_bindings_ = pipeline.bindings_;
        this->push_constant_bytes_ = pipeline.push_constant_bytes_;
        this->table_bound_ = pipeline.bindings_.empty();
        this->push_bound_ = pipeline.push_constant_bytes_ == 0;
    }

    void bind_pipeline(ComputePipeline&&) = delete;

    void bind_descriptor_table(const DescriptorTable& table) {
        if (!this->resource_ || this->state_ != RecordingState::Recording) {
            throw std::logic_error("CommandList::bind_descriptor_table() requires an active recording");
        }
        if (!this->pipeline_bound_) {
            throw std::logic_error("Bind a pipeline before binding a descriptor table");
        }
        if (!table.resource_) {
            throw std::invalid_argument("CommandList::bind_descriptor_table() requires a valid descriptor table");
        }
        if (!std::ranges::equal(table.bindings_, this->pipeline_bindings_)) {
            throw std::invalid_argument("Descriptor table layout does not match the bound pipeline");
        }
        this->resource_->bind_descriptor_table(*table.resource_);
        this->table_bound_ = true;
    }

    void bind_descriptor_table(DescriptorTable&&) = delete;

    void push_constants(std::span<const std::byte> push) {
        if (!this->resource_ || this->state_ != RecordingState::Recording) {
            throw std::logic_error("CommandList::push_constants() requires an active recording");
        }
        if (!this->pipeline_bound_) {
            throw std::logic_error("Bind a pipeline before pushing constants");
        }
        if (push.size() != this->push_constant_bytes_) {
            throw std::invalid_argument("Push constant size does not match the bound pipeline");
        }
        this->resource_->push_constants(push);
        this->push_bound_ = true;
    }

    void dispatch(std::array<uint32_t, 3> groups) {
        if (!this->resource_ || this->state_ != RecordingState::Recording) {
            throw std::logic_error("CommandList::dispatch() requires an active recording");
        }
        if (!this->pipeline_bound_) {
            throw std::logic_error("Bind a pipeline before dispatch");
        }
        if (!this->table_bound_) {
            throw std::logic_error("Bind a compatible descriptor table before dispatch");
        }
        if (!this->push_bound_) {
            throw std::logic_error("Set push constants before dispatch");
        }
        for (size_t axis = 0; axis < groups.size(); ++axis) {
            if (groups[axis] > this->max_workgroup_count_[axis]) {
                throw std::invalid_argument("CommandList::dispatch() workgroup count exceeds device limit");
            }
        }
        if (!std::ranges::contains(groups, 0u)) {
            this->resource_->dispatch(groups);
        }
    }

    void end() {
        if (!this->resource_ || this->state_ != RecordingState::Recording) {
            throw std::logic_error("CommandList::end() requires an active recording");
        }
        this->resource_->end();
        this->state_ = RecordingState::Executable;
    }

private:
    friend class ComputeDevice;
    friend class Queue;

    void clear_bindings() noexcept {
        this->pipeline_bound_ = false;
        this->table_bound_ = false;
        this->push_bound_ = false;
        this->pipeline_bindings_ = {};
        this->push_constant_bytes_ = 0;
    }

    RecordingState state_ = RecordingState::Reset;
    bool pipeline_bound_ = false;
    bool table_bound_ = false;
    bool push_bound_ = false;
    std::span<const BufferAccess> pipeline_bindings_ {};
    uint32_t push_constant_bytes_ = 0;
    std::array<uint32_t, 3> max_workgroup_count_ {};
    std::unique_ptr<backend::BackendCommands> resource_;
};

// Caller-owned timeline. Successful submissions allocate consecutive values.
export class Fence {
public:
    Fence() = default;
    ~Fence() = default;
    Fence(Fence&&) noexcept = default;
    Fence& operator=(Fence&&) noexcept = default;
    Fence(const Fence&) = delete;
    Fence& operator=(const Fence&) = delete;
    explicit operator bool() const noexcept { return static_cast<bool>(this->fence_); }

    uint64_t completed_value() const {
        if (!this->fence_) {
            throw std::logic_error("Fence::completed_value() requires a valid fence");
        }
        return this->fence_->completed_value();
    }

private:
    friend class Queue;
    friend class ComputeDevice;
    uint64_t submitted_value_ = 0;
    std::unique_ptr<backend::BackendFence> fence_;
};

// Queue operations use the same single-thread host contract as device selection.
// wait_cpu() blocks the CPU; it does not enqueue a GPU-side dependency.
// The device owns its default queue. Destruction never waits implicitly.
export class Queue {
public:
    Queue() = default;
    ~Queue() = default;
    Queue(const Queue&) = delete;
    Queue& operator=(const Queue&) = delete;
    Queue(Queue&&) = delete;
    Queue& operator=(Queue&&) = delete;

    // Returns the fence's next completion value; failure does not advance it.
    uint64_t submit(CommandList& commands, Fence& fence) const {
        if (!commands.resource_ || commands.state_ != RecordingState::Executable) {
            throw std::logic_error("Queue::submit() requires an ended command list");
        }
        if (!fence.fence_) {
            throw std::invalid_argument("Queue::submit() requires a valid fence");
        }
        const uint64_t value = fence.submitted_value_ + 1;
        this->queue_->submit(*commands.resource_, *fence.fence_, value);
        fence.submitted_value_ = value;
        return value;
    }

    // The value must be covered by the initial value or an existing submission.
    void wait_cpu(const Fence& fence, uint64_t value) const {
        if (!fence.fence_) {
            throw std::invalid_argument("Queue::wait_cpu() requires a valid fence");
        }
        this->queue_->wait_cpu(*fence.fence_, value);
    }

    void wait_cpu() const { this->queue_->wait_cpu(); }

private:
    friend class ComputeDevice;
    std::unique_ptr<backend::BackendQueue> queue_;
};

export inline void drain_quietly(Queue& queue) noexcept {
    try {
        queue.wait_cpu();
    } catch (...) {
    }
}

struct DeviceState {
    DeviceState(DeviceInfo device_info, std::unique_ptr<backend::BackendDevice> device)
        : info(std::move(device_info)), backend(std::move(device)), limits(this->backend->limits()) {}
    // The top-level DeviceGuard controls this context's lifetime. Views borrow it.
    DeviceInfo info;
    std::unique_ptr<backend::BackendDevice> backend;
    ComputeLimits limits;
    std::unique_ptr<Queue> queue;
};

uint32_t selected_device = 0;
std::unique_ptr<DeviceState> device_context;

backend::DeviceRegistry enumerate_registry() {
    backend::DeviceRegistry registry;
#ifdef SPLAT_TRANSFORM_BACKEND_D3D12
    registry.append_backend("D3D12", d3d12::enumerate_devices, d3d12::create_device);
#endif
#ifdef SPLAT_TRANSFORM_BACKEND_VULKAN
    registry.append_backend("Vulkan", vulkan::enumerate_devices, vulkan::create_device);
#endif
    return registry;
}

DeviceState& context() {
    if (!device_context) {
        auto [info, backend] = enumerate_registry().create_with_info(selected_device);
        device_context = std::make_unique<DeviceState>(std::move(info), std::move(backend));
    }
    return *device_context;
}

// Device selection and GPU resource/command access are single-threaded.
export std::vector<DeviceInfo> enumerate_devices() { return enumerate_registry().devices(); }

// Uses the global index from enumerate_devices(), not a backend-local index.
// Changing the index releases the current context. Finish GPU work and destroy
// all resources borrowing it before switching devices.
export void select_device(uint32_t index) {
    if (index != selected_device) {
        device_context.reset();
    }
    selected_device = index;
}

// Releases the single shared-use context on scope exit. Keep this top-level
// scope outside all borrowed device views and resources. No implicit GPU wait.
export class DeviceGuard {
public:
    DeviceGuard() = default;
    ~DeviceGuard() { device_context.reset(); }
    DeviceGuard(const DeviceGuard&) = delete;
    DeviceGuard& operator=(const DeviceGuard&) = delete;
};

export uint64_t pipeline_hash(const ComputeShader& shader) noexcept {
    uint64_t constants = 0;
    for (const auto& constant : shader.constants) {
        const std::array<uint32_t, 2> value { constant.id, constant.value };
        // Specialization IDs are unique; addition makes their order irrelevant.
        constants += XXH3_64bits(value.data(), value.size() * sizeof(uint32_t));
    }
    const auto payloads = shader.code.payloads;
    const std::array<uint64_t, 9> fields {
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(payloads.data())),
        static_cast<uint64_t>(payloads.size()),
        shader.code.workgroup_size[0],
        shader.code.workgroup_size[1],
        shader.code.workgroup_size[2],
        shader.push_constant_bytes,
        static_cast<uint64_t>(shader.bindings.size()),
        static_cast<uint64_t>(shader.constants.size()),
        constants,
    };
    uint64_t hash = XXH3_64bits(fields.data(), fields.size() * sizeof(uint64_t));
    for (const auto access : shader.bindings) {
        const auto value = std::to_underlying(access);
        hash = XXH3_64bits_withSeed(&value, sizeof(value), hash);
    }
    return XXH3_64bits_withSeed(shader.entry_point.data(), shader.entry_point.size(), hash);
}

// Copyable borrowed view of the current device context. Copying or
// destroying this view never extends or ends the context's lifetime.
export class ComputeDevice {
public:
    ComputeDevice() : state_(&context()) {}
    const DeviceInfo& info() const { return this->state().info; }
    const ComputeLimits& limits() const { return this->state().limits; }
    MemoryInfo memory_info() const { return this->state().backend->memory_info(); }
    size_t available_memory() const { return this->memory_info().available_bytes; }
    size_t allocation_bytes() const { return this->state().backend->allocation_bytes(); }

    size_t linear_item_limit(uint32_t group_size) const {
        require_positive_group_size(group_size);
        const uint64_t x =
            std::min<uint64_t>(this->limits().workgroup_count[0], std::numeric_limits<uint32_t>::max() / group_size);
        const uint64_t y = std::min<uint64_t>(
            this->limits().workgroup_count[1], std::numeric_limits<uint32_t>::max() / (x * group_size)
        );
        return static_cast<size_t>(x * y * group_size);
    }

    std::array<uint32_t, 3> linear_groups(size_t count, uint32_t group_size) const {
        require_positive_group_size(group_size);
        if (!count) {
            return { 0, 1, 1 };
        }
        const size_t groups = 1 + (count - 1) / group_size;
        const size_t x = std::min<size_t>(groups, this->limits().workgroup_count[0]);
        return { static_cast<uint32_t>(x), static_cast<uint32_t>(1 + (groups - 1) / x), 1 };
    }

    Buffer create_buffer(size_t size, BufferMemory memory = BufferMemory::Device, bool within_budget = false) const {
        if (!size) {
            throw std::invalid_argument("Buffer size must be positive");
        }
        Buffer buffer;
        buffer.size_ = size;
        buffer.memory_ = memory;
        buffer.resource_ = this->state().backend->create_buffer(size, memory, within_budget);
        return buffer;
    }

    ComputePipeline create_pipeline(const ComputeShader& shader) const {
        const auto& limits = this->limits();
        if (shader.bindings.size() > limits.storage_buffer_bindings) {
            throw std::invalid_argument("Shader binding count exceeds device storage buffer binding limit");
        }
        require_aligned(shader.push_constant_bytes, 4, "Shader push constant size must be 4-byte aligned");
        if (shader.push_constant_bytes > limits.push_constant_bytes) {
            throw std::invalid_argument("Shader push constant size exceeds device limit");
        }
        ComputePipeline pipeline;
        pipeline.bindings_ = shader.bindings;
        pipeline.push_constant_bytes_ = shader.push_constant_bytes;
        pipeline.resource_ = this->state().backend->create_pipeline(shader);
        return pipeline;
    }

    // BufferRange[i] populates slot i of the pipeline's descriptor table layout.
    DescriptorTable create_descriptor_table(
        const ComputePipeline& pipeline, std::span<const BufferRange> buffers
    ) const {
        if (!pipeline.resource_) {
            throw std::invalid_argument("Descriptor table creation requires a valid pipeline");
        }
        if (buffers.size() != pipeline.bindings_.size()) {
            throw std::invalid_argument("Descriptor table binding count does not match the pipeline");
        }
        const auto& limits = this->limits();
        std::vector<backend::BackendRange> ranges;
        ranges.reserve(buffers.size());
        for (size_t i = 0; i < buffers.size(); ++i) {
            const auto& binding = buffers[i];
            if (!binding.buffer || !binding.buffer->resource_) {
                throw std::invalid_argument("Descriptor table binding requires a valid buffer");
            }
            const auto& buffer = *binding.buffer;
            if (buffer.memory_ != BufferMemory::Device) {
                throw std::invalid_argument("Descriptor table bindings require device buffers");
            }
            const size_t range_size = resolve_range(
                binding.offset, binding.size, buffer.size_, "Descriptor table buffer range out of bounds"
            );
            if (!range_size) {
                throw std::invalid_argument("Descriptor table buffer range must be non-empty");
            }
            if (range_size > limits.storage_buffer_bytes) {
                throw std::invalid_argument("Descriptor table buffer range exceeds device storage buffer limit");
            }
            require_aligned(
                binding.offset, limits.buffer_offset_alignment,
                "Descriptor table buffer offset does not meet device alignment"
            );
            const auto access = pipeline.bindings_[i];
            for (size_t j = 0; j < i; ++j) {
                if (ranges[j].buffer == buffer.resource_.get() && pipeline.bindings_[j] != access &&
                    ranges_overlap(ranges[j].offset, ranges[j].size, binding.offset, range_size)) {
                    throw std::invalid_argument(
                        "Cannot bind overlapping ranges of the same buffer as both Read and ReadWrite"
                    );
                }
            }
            ranges.push_back({ buffer.resource_.get(), binding.offset, range_size });
        }
        DescriptorTable table;
        table.bindings_ = pipeline.bindings_;
        table.resource_ = this->state().backend->create_descriptor_table(*pipeline.resource_, ranges);
        return table;
    }

    CommandList create_commands() const {
        CommandList list;
        list.max_workgroup_count_ = this->limits().workgroup_count;
        list.resource_ = this->state().backend->create_commands();
        return list;
    }

    Queue& default_queue() const {
        auto& device = this->state();
        if (!device.queue) {
            auto queue = std::make_unique<Queue>();
            queue->queue_ = device.backend->create_queue();
            device.queue = std::move(queue);
        }
        return *device.queue;
    }

    Fence create_fence(uint64_t initial_value = 0) const {
        Fence result;
        result.submitted_value_ = initial_value;
        result.fence_ = this->state().backend->create_fence(initial_value);
        return result;
    }

    bool operator==(const ComputeDevice& other) const = default;

private:
    DeviceState& state() const { return *this->state_; }
    DeviceState* state_;
};

} // namespace splat_transform::gpu
