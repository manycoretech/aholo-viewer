#include <gpu/compute.h>
#include "backend.h"
#include <xxhash.h>
#include <algorithm>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <utility>

namespace splat_transform::gpu {
namespace {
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
} // namespace

uint64_t pipeline_hash(const ComputeShader& shader) noexcept {
    uint64_t constants = 0;
    for (const auto& constant : shader.constants) {
        const std::array<uint32_t, 2> value { constant.id, constant.value };
        // Specialization IDs are unique; addition makes their order irrelevant.
        constants += XXH3_64bits(value.data(), value.size() * sizeof(uint32_t));
    }
    const auto payloads = shader.code.payloads;
    const std::array<uint64_t, 9> fields { static_cast<uint64_t>(reinterpret_cast<uintptr_t>(payloads.data())),
        static_cast<uint64_t>(payloads.size()), shader.code.workgroup_size[0], shader.code.workgroup_size[1],
        shader.code.workgroup_size[2], shader.push_constant_bytes, static_cast<uint64_t>(shader.bindings.size()),
        static_cast<uint64_t>(shader.constants.size()), constants };
    uint64_t hash = XXH3_64bits(fields.data(), fields.size() * sizeof(uint64_t));
    for (const auto access : shader.bindings) {
        const auto value = static_cast<uint32_t>(access);
        hash = XXH3_64bits_withSeed(&value, sizeof(value), hash);
    }
    return XXH3_64bits_withSeed(shader.entry_point.data(), shader.entry_point.size(), hash);
}

struct Buffer::Impl {
    size_t size;
    BufferMemory memory;
    std::unique_ptr<detail::BackendBuffer> resource;
};
Buffer::Buffer() = default;
Buffer::~Buffer() = default;
Buffer::Buffer(Buffer&&) noexcept = default;
Buffer& Buffer::operator=(Buffer&&) noexcept = default;
size_t Buffer::size() const { return this->impl_ ? this->impl_->size : 0; }
std::byte* Buffer::mapped_data() const {
    if (!this->impl_ || this->impl_->memory == BufferMemory::Device) {
        return nullptr;
    }
    return this->impl_->resource->mapped_data();
}
void Buffer::flush() const {
    if (!this->impl_ || this->impl_->memory != BufferMemory::Upload) {
        throw std::logic_error("Buffer flush requires an upload buffer");
    }
    this->impl_->resource->flush();
}
void Buffer::upload(std::span<const std::byte> data) const {
    if (!this->impl_ || this->impl_->memory != BufferMemory::Upload) {
        throw std::logic_error("Buffer upload requires an upload buffer");
    }
    const size_t bytes = std::min(data.size(), this->size());
    if (bytes) {
        std::memcpy(this->impl_->resource->mapped_data(), data.data(), bytes);
        this->impl_->resource->flush();
    }
}
void Buffer::read_into(std::span<std::byte> output, size_t offset) const {
    if (!this->impl_ || this->impl_->memory != BufferMemory::Readback) {
        throw std::logic_error("Buffer readback requires a readback buffer");
    }
    const size_t capacity = this->size();
    const size_t bytes = std::min(output.size(), capacity - std::min(offset, capacity));
    if (bytes) {
        this->impl_->resource->invalidate();
        std::memcpy(output.data(), this->impl_->resource->mapped_data() + offset, bytes);
    }
}

struct ComputePipeline::Impl {
    std::vector<BufferAccess> bindings;
    uint32_t push_constant_bytes = 0;
    std::unique_ptr<detail::BackendPipeline> resource;
};
ComputePipeline::ComputePipeline() = default;
ComputePipeline::~ComputePipeline() = default;
ComputePipeline::ComputePipeline(ComputePipeline&&) noexcept = default;
ComputePipeline& ComputePipeline::operator=(ComputePipeline&&) noexcept = default;

struct DescriptorTable::Impl {
    std::vector<BufferAccess> bindings;
    std::unique_ptr<detail::BackendDescriptorTable> resource;
};
DescriptorTable::DescriptorTable() = default;
DescriptorTable::~DescriptorTable() = default;
DescriptorTable::DescriptorTable(DescriptorTable&&) noexcept = default;
DescriptorTable& DescriptorTable::operator=(DescriptorTable&&) noexcept = default;

struct CommandList::Impl {
    RecordingState state = RecordingState::Reset;
    const ComputePipeline::Impl* pipeline = nullptr;
    bool table_bound = false;
    bool push_bound = false;
    std::array<uint32_t, 3> max_workgroup_count {};
    std::unique_ptr<detail::BackendCommands> resource;

    void clear_bindings() noexcept {
        this->pipeline = nullptr;
        this->table_bound = false;
        this->push_bound = false;
    }
};
CommandList::CommandList() = default;
CommandList::~CommandList() = default;
CommandList::CommandList(CommandList&&) noexcept = default;
CommandList& CommandList::operator=(CommandList&&) noexcept = default;
void CommandList::reset() {
    if (!this->impl_) {
        throw std::logic_error("Cannot reset an uninitialized command list");
    }
    this->impl_->resource->reset();
    this->impl_->state = RecordingState::Reset;
    this->impl_->clear_bindings();
}
void CommandList::begin() {
    if (!this->impl_ || this->impl_->state != RecordingState::Reset) {
        throw std::logic_error("CommandList::begin() requires a new or explicitly reset command list");
    }
    this->impl_->resource->begin();
    this->impl_->state = RecordingState::Recording;
    this->impl_->clear_bindings();
}
void CommandList::copy(
    const Buffer& source, const Buffer& destination, size_t size, size_t source_offset, size_t destination_offset
) {
    if (!this->impl_ || this->impl_->state != RecordingState::Recording) {
        throw std::logic_error("CommandList::copy() requires an active recording");
    }
    if (!source.impl_ || !destination.impl_) {
        throw std::invalid_argument("CommandList::copy() requires valid source and destination buffers");
    }
    if (source.impl_->memory == BufferMemory::Readback || destination.impl_->memory == BufferMemory::Upload) {
        throw std::invalid_argument("Invalid buffer memory direction for CommandList::copy()");
    }
    require_bounds(source_offset, size, source.impl_->size, "CommandList::copy() source range out of bounds");
    require_bounds(
        destination_offset, size, destination.impl_->size, "CommandList::copy() destination range out of bounds"
    );
    if (source.impl_.get() == destination.impl_.get() &&
        ranges_overlap(source_offset, size, destination_offset, size)) {
        throw std::invalid_argument("CommandList::copy() cannot copy overlapping ranges of the same buffer");
    }
    if (!size) {
        return;
    }
    this->impl_->resource->copy(
        { source.impl_->resource.get(), source_offset, size },
        { destination.impl_->resource.get(), destination_offset, size }
    );
}
void CommandList::fill(const Buffer& buffer, uint32_t value, size_t size, size_t offset) {
    if (!this->impl_ || this->impl_->state != RecordingState::Recording) {
        throw std::logic_error("CommandList::fill() requires an active recording");
    }
    if (!buffer.impl_ || buffer.impl_->memory != BufferMemory::Device) {
        throw std::invalid_argument("CommandList::fill() requires a device buffer");
    }
    const size_t bytes = resolve_range(offset, size, buffer.impl_->size, "CommandList::fill() range out of bounds");
    require_aligned(offset, 4, "CommandList::fill() offset must be 4-byte aligned");
    require_aligned(bytes, 4, "CommandList::fill() size must be 4-byte aligned");
    if (!bytes) {
        return;
    }
    this->impl_->resource->fill({ buffer.impl_->resource.get(), offset, bytes }, value);
}
void CommandList::bind_pipeline(const ComputePipeline& pipeline) {
    if (!this->impl_ || this->impl_->state != RecordingState::Recording) {
        throw std::logic_error("CommandList::bind_pipeline() requires an active recording");
    }
    if (!pipeline.impl_) {
        throw std::invalid_argument("CommandList::bind_pipeline() requires a valid pipeline");
    }
    this->impl_->resource->bind_pipeline(*pipeline.impl_->resource);
    this->impl_->pipeline = pipeline.impl_.get();
    this->impl_->table_bound = pipeline.impl_->bindings.empty();
    this->impl_->push_bound = pipeline.impl_->push_constant_bytes == 0;
}
void CommandList::bind_descriptor_table(const DescriptorTable& table) {
    if (!this->impl_ || this->impl_->state != RecordingState::Recording) {
        throw std::logic_error("CommandList::bind_descriptor_table() requires an active recording");
    }
    if (!this->impl_->pipeline) {
        throw std::logic_error("Bind a pipeline before binding a descriptor table");
    }
    if (!table.impl_) {
        throw std::invalid_argument("CommandList::bind_descriptor_table() requires a valid descriptor table");
    }
    if (table.impl_->bindings != this->impl_->pipeline->bindings) {
        throw std::invalid_argument("Descriptor table layout does not match the bound pipeline");
    }
    this->impl_->resource->bind_descriptor_table(*table.impl_->resource);
    this->impl_->table_bound = true;
}
void CommandList::push_constants(std::span<const std::byte> push) {
    if (!this->impl_ || this->impl_->state != RecordingState::Recording) {
        throw std::logic_error("CommandList::push_constants() requires an active recording");
    }
    if (!this->impl_->pipeline) {
        throw std::logic_error("Bind a pipeline before pushing constants");
    }
    if (push.size() != this->impl_->pipeline->push_constant_bytes) {
        throw std::invalid_argument("Push constant size does not match the bound pipeline");
    }
    this->impl_->resource->push_constants(push);
    this->impl_->push_bound = true;
}
void CommandList::dispatch(std::array<uint32_t, 3> groups) {
    if (!this->impl_ || this->impl_->state != RecordingState::Recording) {
        throw std::logic_error("CommandList::dispatch() requires an active recording");
    }
    if (!this->impl_->pipeline) {
        throw std::logic_error("Bind a pipeline before dispatch");
    }
    if (!this->impl_->table_bound) {
        throw std::logic_error("Bind a compatible descriptor table before dispatch");
    }
    if (!this->impl_->push_bound) {
        throw std::logic_error("Set push constants before dispatch");
    }
    for (size_t axis = 0; axis < groups.size(); ++axis) {
        if (groups[axis] > this->impl_->max_workgroup_count[axis]) {
            throw std::invalid_argument("CommandList::dispatch() workgroup count exceeds device limit");
        }
    }
    if (std::ranges::find(groups, 0) == groups.end()) {
        this->impl_->resource->dispatch(groups);
    }
}
void CommandList::end() {
    if (!this->impl_ || this->impl_->state != RecordingState::Recording) {
        throw std::logic_error("CommandList::end() requires an active recording");
    }
    this->impl_->resource->end();
    this->impl_->state = RecordingState::Executable;
}

namespace detail {
struct FenceState {
    uint64_t submitted_value;
    std::unique_ptr<BackendFence> fence;
};
} // namespace detail
Fence::Fence() = default;
Fence::~Fence() = default;
Fence::Fence(Fence&&) noexcept = default;
Fence& Fence::operator=(Fence&&) noexcept = default;
uint64_t Fence::completed_value() const {
    if (!this->state_) {
        throw std::logic_error("Fence::completed_value() requires a valid fence");
    }
    return this->state_->fence->completed_value();
}
Queue::Queue() = default;
Queue::~Queue() = default;
uint64_t Queue::submit(CommandList& commands, Fence& fence) const {
    if (!commands.impl_ || commands.impl_->state != RecordingState::Executable) {
        throw std::logic_error("Queue::submit() requires an ended command list");
    }
    if (!fence.state_) {
        throw std::invalid_argument("Queue::submit() requires a valid fence");
    }
    const uint64_t value = fence.state_->submitted_value + 1;
    this->queue_->submit(*commands.impl_->resource, *fence.state_->fence, value);
    fence.state_->submitted_value = value;
    return value;
}
void Queue::wait_cpu(const Fence& fence, uint64_t value) const {
    if (!fence.state_) {
        throw std::invalid_argument("Queue::wait_cpu() requires a valid fence");
    }
    this->queue_->wait_cpu(*fence.state_->fence, value);
}
void Queue::wait_cpu() const { this->queue_->wait_cpu(); }
ComputeDevice::ComputeDevice() : state_(&detail::context()) {}
detail::DeviceState& ComputeDevice::state() const { return *this->state_; }
const DeviceInfo& ComputeDevice::info() const { return this->state().info; }
const ComputeLimits& ComputeDevice::limits() const { return this->state().limits; }
MemoryInfo ComputeDevice::memory_info() const { return this->state().backend->memory_info(); }
size_t ComputeDevice::available_memory() const { return this->memory_info().available_bytes; }
size_t ComputeDevice::allocation_bytes() const { return this->state().backend->allocation_bytes(); }
size_t ComputeDevice::linear_item_limit(uint32_t group_size) const {
    require_positive_group_size(group_size);
    const uint64_t x =
        std::min<uint64_t>(this->limits().workgroup_count[0], std::numeric_limits<uint32_t>::max() / group_size);
    const uint64_t y =
        std::min<uint64_t>(this->limits().workgroup_count[1], std::numeric_limits<uint32_t>::max() / (x * group_size));
    return static_cast<size_t>(x * y * group_size);
}
std::array<uint32_t, 3> ComputeDevice::linear_groups(size_t count, uint32_t group_size) const {
    require_positive_group_size(group_size);
    if (!count) {
        return { 0, 1, 1 };
    }
    const size_t groups = 1 + (count - 1) / group_size;
    const size_t x = std::min<size_t>(groups, this->limits().workgroup_count[0]);
    return { static_cast<uint32_t>(x), static_cast<uint32_t>(1 + (groups - 1) / x), 1 };
}
Buffer ComputeDevice::create_buffer(size_t size, BufferMemory memory, bool within_budget) const {
    if (!size) {
        throw std::invalid_argument("Buffer size must be positive");
    }
    Buffer buffer;
    buffer.impl_ = std::make_unique<Buffer::Impl>(
        size, memory, this->state().backend->create_buffer(size, memory, within_budget)
    );
    return buffer;
}
ComputePipeline ComputeDevice::create_pipeline(const ComputeShader& shader) const {
    const auto& limits = this->limits();
    if (shader.bindings.size() > limits.storage_buffer_bindings) {
        throw std::invalid_argument("Shader binding count exceeds device storage buffer binding limit");
    }
    require_aligned(shader.push_constant_bytes, 4, "Shader push constant size must be 4-byte aligned");
    if (shader.push_constant_bytes > limits.push_constant_bytes) {
        throw std::invalid_argument("Shader push constant size exceeds device limit");
    }
    ComputePipeline pipeline;
    pipeline.impl_ = std::make_unique<ComputePipeline::Impl>(
        shader.bindings, shader.push_constant_bytes, this->state().backend->create_pipeline(shader)
    );
    return pipeline;
}
DescriptorTable ComputeDevice::create_descriptor_table(
    const ComputePipeline& pipeline, std::span<const BufferRange> buffers
) const {
    if (!pipeline.impl_) {
        throw std::invalid_argument("Descriptor table creation requires a valid pipeline");
    }
    if (buffers.size() != pipeline.impl_->bindings.size()) {
        throw std::invalid_argument("Descriptor table binding count does not match the pipeline");
    }
    const auto& limits = this->limits();
    std::vector<detail::BackendRange> ranges;
    ranges.reserve(buffers.size());
    for (size_t i = 0; i < buffers.size(); ++i) {
        const auto& binding = buffers[i];
        if (!binding.buffer || !binding.buffer->impl_) {
            throw std::invalid_argument("Descriptor table binding requires a valid buffer");
        }
        const auto& buffer = *binding.buffer->impl_;
        if (buffer.memory != BufferMemory::Device) {
            throw std::invalid_argument("Descriptor table bindings require device buffers");
        }
        const size_t range_size =
            resolve_range(binding.offset, binding.size, buffer.size, "Descriptor table buffer range out of bounds");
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
        const auto access = pipeline.impl_->bindings[i];
        for (size_t j = 0; j < i; ++j) {
            if (ranges[j].buffer == buffer.resource.get() && pipeline.impl_->bindings[j] != access &&
                ranges_overlap(ranges[j].offset, ranges[j].size, binding.offset, range_size)) {
                throw std::invalid_argument(
                    "Cannot bind overlapping ranges of the same buffer as both Read and ReadWrite"
                );
            }
        }
        ranges.push_back({ buffer.resource.get(), binding.offset, range_size });
    }
    DescriptorTable table;
    table.impl_ = std::make_unique<DescriptorTable::Impl>(
        pipeline.impl_->bindings, this->state().backend->create_descriptor_table(*pipeline.impl_->resource, ranges)
    );
    return table;
}
CommandList ComputeDevice::create_commands() const {
    CommandList list;
    list.impl_ = std::make_unique<CommandList::Impl>();
    list.impl_->max_workgroup_count = this->limits().workgroup_count;
    list.impl_->resource = this->state().backend->create_commands();
    return list;
}
Queue& ComputeDevice::default_queue() const {
    auto& device = this->state();
    if (!device.queue) {
        auto queue = std::make_unique<Queue>();
        queue->queue_ = device.backend->create_queue();
        device.queue = std::move(queue);
    }
    return *device.queue;
}
Fence ComputeDevice::create_fence(uint64_t initial_value) const {
    Fence result;
    result.state_ =
        std::make_unique<detail::FenceState>(initial_value, this->state().backend->create_fence(initial_value));
    return result;
}
} // namespace splat_transform::gpu
