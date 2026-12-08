#pragma once
#include "backend.h"
#include <D3D12MemAlloc.h>
#include <directx/d3d12.h>
#include <dxgi1_6.h>
#include <wil/com.h>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace splat_transform::gpu::d3d12 {
class Buffer final : public detail::BackendBuffer {
public:
    Buffer(D3D12MA::Allocator* allocator, size_t size, BufferMemory memory, bool within_budget);
    ~Buffer() override;
    ID3D12Resource* handle() const { return this->resource_.get(); }
    D3D12_GPU_VIRTUAL_ADDRESS gpu_address() const { return this->resource_->GetGPUVirtualAddress(); }
    BufferMemory memory() const { return this->memory_; }
    std::byte* mapped_data() override;
    void flush() override;
    void invalidate() override;

private:
    BufferMemory memory_;
    wil::com_ptr<D3D12MA::Allocation> allocation_;
    wil::com_ptr<ID3D12Resource> resource_;
    std::byte* mapped_ = nullptr;
};
struct Pipeline final : detail::BackendPipeline {
    wil::com_ptr<ID3D12RootSignature> root_signature;
    wil::com_ptr<ID3D12PipelineState> pso;
    std::vector<BufferAccess> bindings;
    uint32_t push_constant_bytes = 0;
};
class Commands;
class Queue;
class Device final : public detail::BackendDevice {
public:
    explicit Device(uint32_t index);
    ~Device() override;
    ComputeLimits limits() const override;
    size_t available_memory() const override;
    size_t allocation_bytes() const override;
    std::unique_ptr<detail::BackendBuffer> create_buffer(size_t size, BufferMemory memory, bool within_budget) override;
    std::unique_ptr<detail::BackendPipeline> create_pipeline(const ComputeShader& shader) override;
    std::unique_ptr<detail::BackendDescriptorTable> create_descriptor_table(
        detail::BackendPipeline& pipeline, std::span<const detail::BackendRange> buffers
    ) override;
    std::unique_ptr<detail::BackendCommands> create_commands() override;
    std::unique_ptr<detail::BackendQueue> create_queue() override;
    std::unique_ptr<detail::BackendFence> create_fence(uint64_t initial_value) override;

private:
    friend class Commands;
    friend class Queue;
    wil::com_ptr<IDXGIAdapter1> adapter_;
    wil::com_ptr<ID3D12Device10> device_;
    wil::com_ptr<ID3D12CommandQueue> queue_;
    wil::com_ptr<D3D12MA::Allocator> allocator_;
    wil::com_ptr<ID3D12RootSignature> fill_root_signature_;
    wil::com_ptr<ID3D12PipelineState> fill_pso_;
    size_t storage_limit_ = 0;
};
} // namespace splat_transform::gpu::d3d12
