#include <gpu/compute.h>
#include <gpu/context.h>
#include <shaders/compact.h>
#include <shaders/expand.h>
#include <utility/string.h>
#include <algorithm>
#include <charconv>
#include <chrono>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>

using namespace splat_transform;
namespace {
template<class T>
constexpr bool UNIQUE_OWNER = !std::is_copy_constructible_v<T> && !std::is_copy_assignable_v<T> &&
                              std::is_nothrow_move_constructible_v<T> && std::is_nothrow_move_assignable_v<T>;
static_assert(UNIQUE_OWNER<gpu::Buffer> && UNIQUE_OWNER<gpu::ComputePipeline> && UNIQUE_OWNER<gpu::DescriptorTable>);
static_assert(UNIQUE_OWNER<gpu::CommandList> && UNIQUE_OWNER<gpu::Fence>);
static_assert(std::is_trivially_copyable_v<gpu::ComputeDevice>);
static_assert(!std::is_copy_constructible_v<gpu::Queue> && !std::is_move_constructible_v<gpu::Queue>);

void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}
template<class Exception, class Fn>
void require_throws(Fn&& fn, const char* message) {
    try {
        fn();
    } catch (const Exception&) {
        return;
    }
    throw std::runtime_error(message);
}
gpu::ComputeShader shader(gpu::ShaderCode code) {
    return { "same-name", code, { gpu::BufferAccess::Read, gpu::BufferAccess::ReadWrite }, 20 };
}
void transfers_and_lifetimes(const gpu::ComputeDevice& device) {
    auto& queue = device.default_queue();
    auto fence = device.create_fence();
    uint64_t completion = 0;
    require(fence.completed_value() == 0, "New fence should start at zero");
    queue.wait_cpu(fence, 0);
    const auto initial = device.allocation_bytes();
    {
        const std::array<uint32_t, 4> pattern { 0x12345678, 0x12345678, 0x12345678, 0x12345678 };
        auto upload = device.create_buffer(16, gpu::BufferMemory::Upload);
        upload.upload(std::as_bytes(std::span(pattern)));
        auto readback = device.create_buffer(16, gpu::BufferMemory::Readback);
        const auto staging_bytes = device.allocation_bytes();
        auto storage = device.create_buffer(16);
        auto commands = device.create_commands();
        commands.begin();
        commands.copy(upload, storage, 16);
        commands.copy(storage, readback, 16);
        commands.end();
        completion = queue.submit(commands, fence);
        require(completion == 1, "First submission did not return fence value 1");
        device.default_queue().wait_cpu(fence, completion);
        require(fence.completed_value() == 1, "Wait did not advance the caller-owned fence");
        completion = queue.submit(commands, fence);
        require(completion == 2, "Resubmission did not advance the fence to 2");
        queue.wait_cpu();
        require(fence.completed_value() == 2, "Queue CPU wait did not complete submitted values");
        std::array<uint32_t, 4> result {};
        readback.read_into(std::as_writable_bytes(std::span(result)));
        require(result == pattern, "GPU upload/copy/readback changed data");

        commands.reset();
        commands.begin();
        commands.fill(storage, 0xCAFEBABEu, 8, 4);
        commands.copy(storage, readback, 16);
        commands.end();
        completion = queue.submit(commands, fence);
        queue.wait_cpu(fence, completion);
        readback.read_into(std::as_writable_bytes(std::span(result)));
        require(
            result == std::array<uint32_t, 4> { 0x12345678, 0xCAFEBABE, 0xCAFEBABE, 0x12345678 },
            "GPU partial fill did not update only the requested range with the requested value"
        );
        // Byte-granularity copy and non-overlapping self-copy on the same buffer.
        const std::array<uint8_t, 5> bytes { 0x11, 0x22, 0x33, 0x44, 0x55 };
        upload.upload(std::as_bytes(std::span(bytes)));
        commands.reset();
        commands.begin();
        commands.fill(storage);
        commands.copy(upload, storage, bytes.size(), 0, 1);
        commands.copy(storage, storage, bytes.size(), 1, 9);
        require_throws<std::invalid_argument>(
            [&] { commands.copy(storage, storage, bytes.size(), 1, 4); },
            "Overlapping same-buffer copy was accepted"
        );
        commands.copy(storage, readback, 16);
        commands.end();
        completion = queue.submit(commands, fence);
        queue.wait_cpu(fence, completion);
        std::array<uint8_t, 16> copied {};
        readback.read_into(std::as_writable_bytes(std::span(copied)));
        require(
            std::ranges::equal(std::span(copied).subspan(1, 5), bytes) &&
                std::ranges::equal(std::span(copied).subspan(9, 5), bytes),
            "Byte-granularity or same-buffer non-overlapping copy changed data"
        );
        // Completion permits release. The unused recording must not retain it.
        storage = {};
        require(device.allocation_bytes() == staging_bytes, "Command recording retained a released buffer");
        commands.reset();
    }
    require(device.allocation_bytes() == initial, "Destroyed commands retained allocations");
    {
        const uint32_t value = 91;
        auto upload = device.create_buffer(4, gpu::BufferMemory::Upload);
        upload.upload(std::as_bytes(std::span(&value, 1)));
        auto readback = device.create_buffer(4, gpu::BufferMemory::Readback);
        auto storage = device.create_buffer(4);
        auto commands = device.create_commands();
        try {
            commands.begin();
            commands.copy(upload, storage, 4);
            commands.copy(storage, readback, 4);
            commands.end();
            completion = queue.submit(commands, fence);
            throw std::runtime_error("simulated task failure after submission");
        } catch (const std::runtime_error&) {
            // Owners remain in scope until exception cleanup observes completion.
            queue.wait_cpu();
        }
        uint32_t result = 0;
        readback.read_into(std::as_writable_bytes(std::span(&result, 1)));
        require(result == 91, "Caller-owned exception cleanup did not complete the transfer");
    }
    require(device.allocation_bytes() == initial, "Exceptional destruction leaked task resources");
}
void explicit_command_reset(const gpu::ComputeDevice& device) {
    auto& queue = device.default_queue();
    auto fence = device.create_fence();
    auto commands = device.create_commands();
    const std::array<uint32_t, 2> initial_words { 13, 29 };
    auto upload = device.create_buffer(8, gpu::BufferMemory::Upload);
    upload.upload(std::as_bytes(std::span(initial_words)));
    auto storage = device.create_buffer(8);
    auto readback = device.create_buffer(8, gpu::BufferMemory::Readback);
    commands.begin();
    commands.copy(upload, storage, 8);
    commands.end();
    auto completion = queue.submit(commands, fence);
    queue.wait_cpu(fence, completion);

    commands.reset();
    commands.begin();
    commands.fill(storage, 0, 4, 0);
    // Discard an unfinished recording without ever executing its writes.
    commands.reset();
    commands.begin();
    commands.fill(storage, 0, 4, 4);
    commands.copy(storage, readback, 8);
    commands.end();
    completion = queue.submit(commands, fence);
    queue.wait_cpu(fence, completion);
    std::array<uint32_t, 2> result {};
    readback.read_into(std::as_writable_bytes(std::span(result)));
    require(result == std::array<uint32_t, 2> { 13, 0 }, "Explicit reset did not discard the previous recording");
}
void pipeline_bindings(const gpu::ComputeDevice& device) {
    auto& queue = device.default_queue();
    auto fence = device.create_fence();
    using enum gpu::BufferMemory;
    const auto expand = device.create_pipeline(shader(shaders::expand));
    const auto compact = device.create_pipeline(shader(shaders::compact));
    const std::array<uint32_t, 3> packed { 0, 0x80000001, 0x40000002 };
    const std::array<uint32_t, 5> parameters { 4, 4, 4, 1, 1 };
    auto upload = device.create_buffer(sizeof(packed), Upload);
    auto blocks = device.create_buffer(sizeof(packed));
    auto dense = device.create_buffer(8);
    auto masks = device.create_buffer(8);
    auto scratch = device.create_buffer(8);
    auto readback = device.create_buffer(8, Readback);
    upload.upload(std::as_bytes(std::span(packed)));
    auto commands = device.create_commands();
    commands.begin();
    commands.copy(upload, blocks, sizeof(packed));
    commands.fill(dense);
    const std::array<gpu::BufferRange, 2> expansion { gpu::BufferRange { &blocks }, { &dense } };
    const std::array<gpu::BufferRange, 2> compaction { gpu::BufferRange { &dense }, { &masks } };
    const auto expansion_table = device.create_descriptor_table(expand, expansion);
    // Layout compatibility is independent of shader code and pipeline identity.
    const auto compaction_table = device.create_descriptor_table(expand, compaction);
    commands.bind_pipeline(expand);
    commands.bind_descriptor_table(expansion_table);
    commands.push_constants(std::as_bytes(std::span(parameters)));
    // Filling another buffer between binding and dispatch must preserve compute bindings.
    commands.fill(scratch, 0x55AA55AAu);
    commands.dispatch({ 1, 1, 1 });
    commands.bind_pipeline(compact);
    commands.bind_descriptor_table(compaction_table);
    commands.push_constants(std::as_bytes(std::span(parameters)));
    commands.dispatch({ 1, 1, 1 });
    commands.copy(masks, readback, 8);
    commands.end();
    auto completion = queue.submit(commands, fence);
    queue.wait_cpu(fence, completion);
    std::array<uint32_t, 2> result {};
    readback.read_into(std::as_writable_bytes(std::span(result)));
    require(
        result == std::array<uint32_t, 2> { packed[1], packed[2] },
        "Independent same-name pipelines or interleaved fill changed shader behavior"
    );
    commands.reset();
    commands.begin();
    commands.fill(masks);
    commands.bind_pipeline(compact);
    commands.bind_descriptor_table(compaction_table);
    commands.push_constants(std::as_bytes(std::span(parameters)));
    commands.dispatch({ 1, 1, 1 });
    commands.copy(masks, readback, 8);
    commands.end();
    completion = queue.submit(commands, fence);
    queue.wait_cpu(fence, completion);
    readback.read_into(std::as_writable_bytes(std::span(result)));
    require(
        result == std::array<uint32_t, 2> { packed[1], packed[2] },
        "Command reset invalidated a reusable descriptor table"
    );
    require(device.linear_groups(0, 64) == std::array<uint32_t, 3> { 0, 1, 1 }, "Empty linear dispatch is not empty");
    require(
        device.linear_groups(65, 64) == std::array<uint32_t, 3> { 2, 1, 1 },
        "Linear dispatch hardcodes a shader workgroup size"
    );
    // Non-overlapping Read and ReadWrite subranges of one buffer can share a descriptor table.
    const size_t align = std::max<size_t>(device.limits().buffer_offset_alignment, sizeof(packed));
    auto combined = device.create_buffer(align + 8);
    const std::array<gpu::BufferRange, 2> subranges {
        gpu::BufferRange { &combined, 0, sizeof(packed) },
        { &combined, align, 8 },
    };
    const auto combined_table = device.create_descriptor_table(expand, subranges);
    commands.reset();
    commands.begin();
    commands.fill(combined);
    commands.copy(upload, combined, sizeof(packed), 0, 0);
    commands.bind_pipeline(expand);
    commands.bind_descriptor_table(combined_table);
    commands.push_constants(std::as_bytes(std::span(parameters)));
    commands.dispatch({ 1, 1, 1 });
    commands.copy(combined, readback, 8, align, 0);
    commands.end();
    completion = queue.submit(commands, fence);
    queue.wait_cpu(fence, completion);
    readback.read_into(std::as_writable_bytes(std::span(result)));
    require(
        result == std::array<uint32_t, 2> { packed[1], packed[2] },
        "Disjoint Read and ReadWrite subranges on the same buffer changed shader behavior"
    );
    const std::array<gpu::BufferRange, 2> aliased { gpu::BufferRange { &dense }, { &dense } };
    require_throws<std::invalid_argument>(
        [&] { (void)device.create_descriptor_table(expand, aliased); },
        "Descriptor table allowed overlapping Read and ReadWrite ranges on the same buffer"
    );
    const auto max_groups = device.limits().workgroup_count;
    if (max_groups[0] < std::numeric_limits<uint32_t>::max()) {
        commands.reset();
        commands.begin();
        commands.bind_pipeline(expand);
        commands.bind_descriptor_table(combined_table);
        commands.push_constants(std::as_bytes(std::span(parameters)));
        require_throws<std::invalid_argument>(
            [&] { commands.dispatch({ max_groups[0] + 1, 1, 1 }); },
            "Dispatch exceeding workgroup count limit was accepted"
        );
        commands.reset();
    }
    require_throws<std::invalid_argument>(
        [&] { (void)device.create_buffer(0); }, "Zero-size buffer allocation was accepted"
    );
    require(dense.mapped_data() == nullptr, "Device buffer exposed a host-mapped pointer");
    require_throws<std::logic_error>(
        [&] { dense.upload(std::as_bytes(std::span(packed))); }, "Upload succeeded on a device buffer"
    );
    require_throws<std::logic_error>(
        [&] { upload.read_into(std::as_writable_bytes(std::span(result))); }, "Readback succeeded on an upload buffer"
    );
    gpu::Fence empty_fence;
    require_throws<std::logic_error>(
        [&] { (void)empty_fence.completed_value(); }, "Moved-from fence allowed completed_value()"
    );
    require_throws<std::invalid_argument>(
        [&] { queue.wait_cpu(empty_fence, 0); }, "Moved-from fence was accepted by wait_cpu()"
    );
}
void descriptor_table_lifetimes(const gpu::ComputeDevice& device) {
    auto& queue = device.default_queue();
    auto fence = device.create_fence();
    const auto pipeline = device.create_pipeline(shader(shaders::expand));
    const std::array<uint32_t, 3> packed { 0, 0x80000001, 0x40000002 };
    const std::array<uint32_t, 5> parameters { 4, 4, 4, 1, 1 };
    const auto initial = device.allocation_bytes();
    {
        auto readback = device.create_buffer(8, gpu::BufferMemory::Readback);
        const auto readback_bytes = device.allocation_bytes();
        auto blocks = device.create_buffer(sizeof(packed));
        auto dense = device.create_buffer(8);
        const std::array<gpu::BufferRange, 2> ranges { gpu::BufferRange { &blocks }, { &dense } };
        auto table = device.create_descriptor_table(pipeline, ranges);
        {
            auto upload = device.create_buffer(sizeof(packed), gpu::BufferMemory::Upload);
            upload.upload(std::as_bytes(std::span(packed)));
            auto initialize = device.create_commands();
            initialize.begin();
            initialize.copy(upload, blocks, sizeof(packed));
            initialize.end();
            const auto value = queue.submit(initialize, fence);
            queue.wait_cpu(fence, value);
        }
        auto commands = device.create_commands();
        commands.begin();
        commands.fill(dense);
        commands.bind_pipeline(pipeline);
        commands.bind_descriptor_table(table);
        commands.push_constants(std::as_bytes(std::span(parameters)));
        commands.dispatch({ 1, 1, 1 });
        commands.copy(dense, readback, 8);
        commands.end();
        const auto value = queue.submit(commands, fence);
        queue.wait_cpu(fence, value);
        std::array<uint32_t, 2> result {};
        readback.read_into(std::as_writable_bytes(std::span(result)));
        require(
            result == std::array<uint32_t, 2> { packed[1], packed[2] },
            "Caller-owned descriptor bindings changed dispatch results"
        );
        // Keep the now-unused table and recording alive while releasing buffers.
        blocks = {};
        dense = {};
        require(
            device.allocation_bytes() == readback_bytes, "Descriptor table or recording retained a released buffer"
        );
        commands.reset();
    }
    require(device.allocation_bytes() == initial, "Descriptor table lifetime leaked buffer allocations");
}
void timeline_progress(const gpu::ComputeDevice& device) {
    auto& queue = device.default_queue();
    const uint64_t initial = static_cast<uint64_t>(1) << 40;
    auto fence = device.create_fence(initial);
    require(fence.completed_value() == initial, "Fence truncated its 64-bit initial value");
    queue.wait_cpu(fence, initial);

    const std::array<uint32_t, 3> words { 17, 31, 43 };
    auto upload = device.create_buffer(sizeof(words), gpu::BufferMemory::Upload);
    upload.upload(std::as_bytes(std::span(words)));
    auto storage = device.create_buffer(4);
    auto readback = device.create_buffer(8, gpu::BufferMemory::Readback);
    auto a = device.create_commands();
    a.begin();
    a.copy(upload, storage, 4, 0, 0);
    a.copy(storage, readback, 4);
    a.end();
    auto b = device.create_commands();
    b.begin();
    b.copy(upload, storage, 4, 4, 0);
    b.copy(storage, readback, 4, 0, 4);
    b.end();
    auto unused = device.create_commands();
    unused.begin();
    unused.end();
    const auto first = queue.submit(a, fence);
    auto moved_fence = std::move(fence);
    auto moved_commands = std::move(a);
    require(!fence, "Moving a fence did not transfer unique ownership");
    fence = std::move(moved_fence);
    a = std::move(moved_commands);
    const auto second = queue.submit(b, fence);
    require(first == initial + 1 && second == first + 1, "Moving owners changed pending completion values");
    queue.wait_cpu(fence, first);
    a.reset();
    queue.wait_cpu(fence, second);
    b.reset();
    require(fence.completed_value() == second, "Shared timeline lost an in-flight submission");
    queue.wait_cpu(fence, first);
    std::array<uint32_t, 2> result {};
    readback.read_into(std::as_writable_bytes(std::span(result)));
    require(result == std::array<uint32_t, 2> { 17, 31 }, "Timeline completion did not preserve submission order");

    a.begin();
    a.copy(upload, storage, 4, 8, 0);
    a.copy(storage, readback, 4);
    a.end();
    const auto third = queue.submit(a, fence);
    require(third == second + 1, "Re-recorded submission did not advance the fence by one");
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (fence.completed_value() < third) {
        require(std::chrono::steady_clock::now() < deadline, "Fence polling did not observe GPU completion");
    }
    // Polling is also a completion observation and permits explicit command reset.
    a.reset();
    readback.read_into(std::as_writable_bytes(std::span(result)));
    require(result[0] == 43, "Polled completion did not make the transfer available");

    constexpr auto MAX_VALUE = std::numeric_limits<uint64_t>::max();
    auto terminal = device.create_fence(MAX_VALUE - 1);
    const auto last = queue.submit(unused, terminal);
    require(last == MAX_VALUE, "Fence increment truncated the final 64-bit value");
    queue.wait_cpu(terminal, last);
    require(terminal.completed_value() == MAX_VALUE, "Fence truncated its final 64-bit value");

    // A new fence starts its own sequence when replaying the same recording.
    auto fresh = device.create_fence();
    const auto next = queue.submit(unused, fresh);
    require(next == 1, "A new fence inherited another fence's counter");
    queue.wait_cpu(fresh, next);
}
void caller_submission_lifetimes(uint32_t device_index) {
    // The caller owns the context outside all commands, fences and resources.
    gpu::DeviceGuard owner;
    gpu::select_device(device_index);
    const gpu::ComputeDevice device;
    const std::array<uint32_t, 4> words { 13, 29, 47, 47 };
    auto upload = device.create_buffer(sizeof(words), gpu::BufferMemory::Upload);
    upload.upload(std::as_bytes(std::span(words)));
    auto readback = device.create_buffer(8, gpu::BufferMemory::Readback);
    {
        auto& queue = device.default_queue();
        auto first = device.create_fence(5);
        auto second = device.create_fence();
        uint64_t first_value = 0, second_value = 0;
        require(first.completed_value() == 5, "Initial fence value was ignored");
        queue.wait_cpu(first, 5);
        {
            auto storage = device.create_buffer(4);
            auto a = device.create_commands();
            a.begin();
            a.copy(upload, storage, 4, 0, 0);
            a.copy(storage, readback, 4);
            a.end();
            auto b = device.create_commands();
            b.begin();
            b.copy(upload, storage, 4, 4, 0);
            b.copy(storage, readback, 4, 0, 4);
            b.end();
            first_value = queue.submit(a, first);
            second_value = queue.submit(b, second);
            queue.wait_cpu(second, second_value);
        }
        require(
            first_value == 6 && second_value == 1, "Independent fences did not allocate their own completion values"
        );
        require(
            first.completed_value() == first_value && second.completed_value() == second_value,
            "Waiting on a later fence did not complete earlier submissions"
        );
        std::array<uint32_t, 2> result {};
        readback.read_into(std::as_writable_bytes(std::span(result)));
        require(result == std::array<uint32_t, 2> { 13, 29 }, "Queue submission order changed transfer results");
        {
            auto storage = device.create_buffer(8);
            auto commands = device.create_commands();
            commands.begin();
            commands.copy(upload, storage, 8, 8, 0);
            commands.copy(storage, readback, 8);
            commands.end();
            const auto value = queue.submit(commands, first);
            queue.wait_cpu(first, value);
        }
    }
    std::array<uint32_t, 2> result {};
    readback.read_into(std::as_writable_bytes(std::span(result)));
    require(
        result == std::array<uint32_t, 2> { 47, 47 },
        "Explicit completion did not preserve caller-owned transfer results"
    );
}
void borrowed_device_views(const gpu::ComputeDevice& device) {
    const auto initial = device.allocation_bytes();
    {
        const uint32_t value = 71;
        auto upload = device.create_buffer(4, gpu::BufferMemory::Upload);
        upload.upload(std::as_bytes(std::span(&value, 1)));
        gpu::Buffer storage;
        {
            const auto view = device;
            require(view == device, "Copying a borrowed view changed its context");
            storage = view.create_buffer(4);
        }
        // Destroying a view does not destroy its guard-owned context or buffers.
        auto readback = device.create_buffer(4, gpu::BufferMemory::Readback);
        auto commands = device.create_commands();
        auto fence = device.create_fence();
        commands.begin();
        commands.copy(upload, storage, 4);
        commands.copy(storage, readback, 4);
        commands.end();
        auto& queue = device.default_queue();
        const auto value_done = queue.submit(commands, fence);
        queue.wait_cpu(fence, value_done);
        uint32_t result = 0;
        readback.read_into(std::as_writable_bytes(std::span(&result, 1)));
        require(result == 71, "Destroyed device view invalidated a borrowed resource");
    }
    require(device.allocation_bytes() == initial, "Borrowed device view retained task resources");
}
void memory_contracts(const gpu::ComputeDevice& device) {
    const auto before = device.memory_info();
    const size_t avail = device.available_memory();
    const auto after = device.memory_info();
    require(before.budget_bytes > 0 && after.budget_bytes > 0, "Device memory budget must be positive");
    require(
        before.available_bytes <= before.budget_bytes && after.available_bytes <= after.budget_bytes,
        "Available device memory cannot exceed total budget"
    );
    const size_t expected_before =
        before.budget_bytes > before.used_bytes ? before.budget_bytes - before.used_bytes : 0;
    const size_t expected_after = after.budget_bytes > after.used_bytes ? after.budget_bytes - after.used_bytes : 0;
    require(
        before.available_bytes == expected_before && after.available_bytes == expected_after,
        "MemoryInfo::available_bytes disagreed with budget - used"
    );
    require(avail <= std::max(before.budget_bytes, after.budget_bytes), "available_memory() exceeded budget_bytes");
    if (before.budget_bytes == after.budget_bytes && before.used_bytes == after.used_bytes) {
        require(avail == before.available_bytes, "available_memory() disagreed with memory_info().available_bytes");
    } else {
        const size_t lo = std::min(before.available_bytes, after.available_bytes);
        const size_t hi = std::max(before.available_bytes, after.available_bytes);
        const size_t tolerance = std::max<size_t>(256ULL * 1024 * 1024, before.budget_bytes / 4);
        require(
            avail + tolerance >= lo && avail <= hi + tolerance,
            "available_memory() was inconsistent with surrounding memory_info().available_bytes snapshots"
        );
    }
    const auto& info = device.info();
    require(
        before.unified_memory == info.unified_memory && after.unified_memory == info.unified_memory,
        "MemoryInfo::unified_memory disagreed with ComputeDevice::info().unified_memory"
    );
    const auto lower_name = utility::lower(info.name);
    if (lower_name.find("warp") != std::string::npos || lower_name.find("basic render") != std::string::npos ||
        lower_name.find("llvmpipe") != std::string::npos || lower_name.find("lavapipe") != std::string::npos) {
        require(info.unified_memory, "Software rasterizer/compute adapter must report unified_memory == true");
    }
    if (lower_name.find("rtx") != std::string::npos || lower_name.find("radeon rx") != std::string::npos) {
        require(!info.unified_memory, "Discrete GPU adapter must report unified_memory == false (even with ReBAR)");
    }
}
void verify_device(const gpu::DeviceInfo& expected) {
    {
        gpu::DeviceGuard owner;
        gpu::select_device(expected.index);
        const gpu::ComputeDevice device;
        const auto& info = device.info();
        require(
            info.index == expected.index && info.api == expected.api && info.name == expected.name &&
                info.uuid == expected.uuid && info.unified_memory == expected.unified_memory,
            "ComputeDevice::info() disagreed with enumerate_devices()"
        );
        memory_contracts(device);
        transfers_and_lifetimes(device);
        explicit_command_reset(device);
        pipeline_bindings(device);
        descriptor_table_lifetimes(device);
        timeline_progress(device);
        borrowed_device_views(device);
    }
    // A later top-level scope can recreate the context after full teardown.
    caller_submission_lifetimes(expected.index);
}
} // namespace
int main(int argc, char** argv) {
    try {
        bool has_selection = false;
        uint32_t selected = 0;
        for (int32_t i = 1; i < argc; ++i) {
            const std::string_view argument(argv[i]);
            if (argument == "--gpu" && i + 1 < argc) {
                const std::string_view value(argv[++i]);
                const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), selected);
                if (error != std::errc {} || end != value.data() + value.size()) {
                    throw std::runtime_error("Expected a nonnegative GPU device index after --gpu");
                }
                has_selection = true;
            } else {
                throw std::runtime_error("Usage: splat_transform_compute_tests [--gpu INDEX]");
            }
        }
        const auto devices = gpu::enumerate_devices();
        require(!devices.empty(), "Compute HAL tests require at least one GPU compute device");
        if (has_selection) {
            require(selected < devices.size(), "Selected GPU device index is out of range");
            verify_device(devices[selected]);
            std::cout << "Compute HAL contracts passed on device " << selected << " (" << devices[selected].name
                      << ")\n";
        } else {
            for (const auto& device : devices) {
                verify_device(device);
                std::cout << "Compute HAL contracts passed on device " << device.index << " (" << device.name
                          << ", api=" << static_cast<uint32_t>(device.api) << ")\n";
            }
        }
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
