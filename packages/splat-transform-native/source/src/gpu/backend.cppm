export module splat_transform.gpu.backend;

import std;
import splat_transform.utility;

export namespace splat_transform {
enum class ComputeBackend : uint8_t {
    Cpu,
    Gpu
};

constexpr bool requires_gpu(ComputeBackend backend) noexcept { return backend == ComputeBackend::Gpu; }
} // namespace splat_transform

export namespace splat_transform::gpu {
using splat_transform::ComputeBackend;
using splat_transform::requires_gpu;

// Serialized values must match ApiType in the JavaScript wrapper.
enum class ApiType : uint32_t {
    Vulkan = 0,
    D3D12 = 1
};

struct DeviceInfo {
    // Zero-based index across all APIs returned by enumerate_devices().
    uint32_t index = 0;
    std::string name;
    ApiType api;
    // API-specific raw version supported by the device. Decode in the caller.
    uint32_t api_version;
    uint32_t vendor_id;
    uint32_t device_id;
    // Backend-reported device identifier; not used for device selection.
    std::string uuid;
    bool unified_memory = false;
};

struct SpecializationConstant {
    uint32_t id;
    uint32_t value;
    bool operator==(const SpecializationConstant&) const = default;
};

enum class ShaderFormat : uint32_t {
    Spirv = 0,
    Dxil = 1
};

struct ShaderVariant {
    std::span<const SpecializationConstant> constants {};
    std::span<const std::byte> bytes {};
};

struct ShaderPayload {
    ShaderFormat format = ShaderFormat::Spirv;
    // Default bytecode module (or full module for backends with native specialization).
    std::span<const std::byte> bytes {};
    // Pre-specialized bytecode table for backends without runtime specialization.
    std::span<const ShaderVariant> variants {};
};

// Generated shader assets are opaque to task code. Each backend selects its
// matching payload without exposing backend formats to callers.
struct ShaderCode {
    std::span<const ShaderPayload> payloads {};
    std::array<uint32_t, 3> workgroup_size {};
    constexpr const ShaderPayload* find(ShaderFormat format) const noexcept {
        const auto it = std::ranges::find(this->payloads, format, &ShaderPayload::format);
        return it != this->payloads.end() ? std::to_address(it) : nullptr;
    }
};

enum class BufferAccess : uint32_t {
    Read,
    ReadWrite
};

struct ComputeShader {
    std::string name;
    ShaderCode code;
    // Ordered storage-buffer slots in descriptor table 0.
    std::vector<BufferAccess> bindings;
    uint32_t push_constant_bytes = 0;
    std::vector<SpecializationConstant> constants {};
    std::string entry_point = "main";
};

struct ComputeLimits {
    size_t storage_buffer_bytes;
    size_t buffer_offset_alignment;
    uint32_t storage_buffer_bindings;
    uint32_t push_constant_bytes;
    uint32_t shared_memory_bytes;
    std::array<uint32_t, 3> workgroup_count;
    std::array<uint32_t, 3> workgroup_size;
    uint32_t workgroup_invocations;
};

struct MemoryInfo {
    size_t budget_bytes = 0;
    size_t used_bytes = 0;
    size_t available_bytes = 0;
    bool unified_memory = false;
};

enum class BufferMemory {
    Device,
    Upload,
    Readback
};

class AllocationFailure : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

} // namespace splat_transform::gpu

export namespace splat_transform::gpu::backend {
// Native handles stay behind these interfaces. Callers own resource lifetimes.
class BackendBuffer {
public:
    virtual ~BackendBuffer() = default;
    virtual std::byte* mapped_data() = 0;
    virtual void flush() = 0;
    virtual void invalidate() = 0;
};

class BackendPipeline {
public:
    virtual ~BackendPipeline() = default;
};

class BackendDescriptorTable {
public:
    virtual ~BackendDescriptorTable() = default;
};

struct BackendRange {
    BackendBuffer* buffer;
    size_t offset;
    size_t size;
};

class BackendCommands {
public:
    // Callers keep recordings and referenced resources alive until completion.
    // Transfer/compute barriers remain adapter responsibilities, and each ended
    // recording must leave device buffers in their backend resting state so the
    // recording can be replayed across submissions without external barriers.
    virtual ~BackendCommands() = default;
    virtual void reset() = 0;
    virtual void begin() = 0;
    virtual void copy(const BackendRange& source, const BackendRange& destination) = 0;
    virtual void fill(const BackendRange& buffer, uint32_t value) = 0;
    virtual void bind_pipeline(BackendPipeline& pipeline) = 0;
    virtual void bind_descriptor_table(BackendDescriptorTable& table) = 0;
    virtual void push_constants(std::span<const std::byte> push) = 0;
    virtual void dispatch(std::array<uint32_t, 3> groups) = 0;
    virtual void end() = 0;
};

class BackendFence {
public:
    virtual ~BackendFence() = default;
    virtual uint64_t completed_value() const = 0;
};

class BackendQueue {
public:
    // The default queue is ordered. CPU waits on a fence complete all submissions
    // before it. Callers must wait before destroying pending resources.
    virtual ~BackendQueue() = default;
    virtual void submit(BackendCommands& commands, BackendFence& fence, uint64_t value) = 0;
    virtual void wait_cpu(BackendFence& fence, uint64_t value) = 0;
    virtual void wait_cpu() = 0;
};

class BackendDevice {
public:
    virtual ~BackendDevice() = default;
    virtual ComputeLimits limits() const = 0;
    // Device-local memory budget, usage, and UMA classification. create_buffer(..., within_budget=true)
    // must throw AllocationFailure instead of silently overcommitting past budget.
    virtual MemoryInfo memory_info() const = 0;
    // Live caller-owned buffer allocation bytes (must drop immediately on destruction).
    virtual size_t allocation_bytes() const = 0;
    virtual std::unique_ptr<BackendBuffer> create_buffer(size_t size, BufferMemory memory, bool within_budget) = 0;
    virtual std::unique_ptr<BackendPipeline> create_pipeline(const ComputeShader& shader) = 0;
    virtual std::unique_ptr<BackendDescriptorTable> create_descriptor_table(
        BackendPipeline& pipeline, std::span<const BackendRange> buffers
    ) = 0;
    virtual std::unique_ptr<BackendCommands> create_commands() = 0;
    virtual std::unique_ptr<BackendQueue> create_queue() = 0;
    virtual std::unique_ptr<BackendFence> create_fence(uint64_t initial_value) = 0;
};

// Each backend contributes devices in its native enumeration order. Only this
// registry assigns public indices and translates them back for device creation.
class DeviceRegistry {
public:
    using Enumerator = std::vector<DeviceInfo> (*)();
    using Factory = std::unique_ptr<BackendDevice> (*)(uint32_t);

    void append(std::vector<DeviceInfo> devices, Factory factory) {
        uint32_t backend_index = 0;
        for (auto& info : devices) {
            info.index = static_cast<uint32_t>(this->entries_.size());
            this->entries_.push_back({ std::move(info), backend_index++, factory });
        }
    }

    // Isolates per-backend enumeration failures so healthy backends remain available.
    void append_backend(std::string_view name, Enumerator enumerate, Factory factory) {
        try {
            this->append(enumerate(), factory);
        } catch (const std::exception& error) {
            this->errors_.push_back(std::string(name) + ": " + error.what());
        } catch (...) {
            this->errors_.push_back(std::string(name) + ": unknown enumeration error");
        }
    }

    std::vector<DeviceInfo> devices() const {
        return this->entries_ | std::views::transform(&Entry::info) | std::ranges::to<std::vector<DeviceInfo>>();
    }

    std::pair<DeviceInfo, std::unique_ptr<BackendDevice>> create_with_info(uint32_t index) const {
        if (this->entries_.empty()) {
            std::string message = "No compatible GPU device is available";
            if (!this->errors_.empty()) {
                message += " (";
                message += this->errors_ | std::views::join_with(std::string_view("; ")) |
                           std::ranges::to<std::string>();
                message += ')';
            }
            throw std::runtime_error(message);
        }
        if (index >= this->entries_.size()) {
            utility::logger().warn(
                "GPU device index ", index, " is out of range (", this->entries_.size(),
                " available); falling back to GPU 0 (", this->entries_[0].info.name, ")"
            );
            index = 0;
        }
        const auto& entry = this->entries_[index];
        return { entry.info, entry.factory(entry.backend_index) };
    }

    std::unique_ptr<BackendDevice> create(uint32_t index) const { return this->create_with_info(index).second; }

private:
    struct Entry {
        DeviceInfo info;
        uint32_t backend_index;
        Factory factory;
    };
    std::vector<Entry> entries_;
    std::vector<std::string> errors_;
};
} // namespace splat_transform::gpu::backend
