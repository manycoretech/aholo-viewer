#pragma once
#include <ankerl/unordered_dense.h>
#include <gpu/compute.h>
#include <storage/memory_budget.h>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <vector>

namespace splat_transform::voxel {
struct BufferData {
    std::span<const std::byte> bytes;
    size_t size = 0;
    std::span<std::byte> output {};
    // Preserve this slot only if its contents are already current. Allocation
    // growth falls back to uploading bytes (or clearing when requested).
    bool reuse = false;
    bool clear = true;
};
struct ComputeStage {
    gpu::ComputeShader shader;
    std::vector<uint32_t> bindings;
    std::span<const std::byte> push;
    std::array<uint32_t, 3> groups {};
};
struct StreamSlotBinding {
    size_t size = 0;
    bool clear = false;
};

// Synchronous sequences and bounded-staging streaming dispatches reuse one shared
// pipeline cache, device buffer pool, and MemoryBudget reservation.
// Shader bytecode must remain immutable and alive for the workspace lifetime.
class GpuWorkspace {
public:
    explicit GpuWorkspace(gpu::ComputeDevice device = {});
    GpuWorkspace(const GpuWorkspace&) = delete;
    GpuWorkspace& operator=(const GpuWorkspace&) = delete;
    GpuWorkspace(GpuWorkspace&&) noexcept = default;
    GpuWorkspace& operator=(GpuWorkspace&&) noexcept = default;
    const gpu::ComputeDevice& device() const noexcept { return this->device_; }
    bool is_uma() const noexcept { return this->uma_; }

    void execute(
        const gpu::ComputeShader& shader, const std::vector<BufferData>& bindings, std::span<const std::byte> push,
        std::array<uint32_t, 3> groups
    );
    void execute_chain(const std::vector<BufferData>& bindings, const std::vector<ComputeStage>& stages);

    // Bounded double-buffered upload/readback helpers for full-cloud single-dispatch paths.
    void upload_bytes(size_t slot, std::span<const std::byte> data);
    void upload_streamed(
        size_t slot, size_t total_bytes, const std::function<size_t(std::byte*, size_t)>& fill_chunk
    );
    void dispatch(
        const gpu::ComputeShader& shader, std::span<const StreamSlotBinding> slots, std::span<const std::byte> push,
        std::array<uint32_t, 3> groups, std::optional<size_t> readback_slot = std::nullopt,
        std::span<std::byte> readback_output = {}
    );

    // Release oversized temporary staging/storage slots once an operation finishes.
    void trim(size_t max_retained_bytes = 32 * 1024 * 1024);

private:
    uint64_t ensure_pipeline(const gpu::ComputeShader& shader);
    void ensure_slot_count(size_t count);
    bool ensure_buffer(gpu::Buffer& buffer, size_t size, gpu::BufferMemory memory);
    void submit_and_wait(gpu::CommandList& cmd);
    void download_bytes(size_t slot, std::span<std::byte> output);
    uint64_t accounted_bytes() const noexcept;
    void sync_reservation();

    gpu::ComputeDevice device_;
    bool uma_ = false;
    storage::ScopedReservation reservation_;
    ankerl::unordered_dense::map<uint64_t, gpu::ComputePipeline> pipelines_;
    std::vector<gpu::Buffer> storage_, uploads_, downloads_;
    std::array<gpu::Buffer, 2> stream_uploads_;
    gpu::Buffer stream_readback_;
};
} // namespace splat_transform::voxel
