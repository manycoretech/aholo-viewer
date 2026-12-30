#include "d3d12_context.h"
#include <gpu/context.h>
#include <shaders/fill_buffer.h>
#include <utility/logger.h>
#include <Windows.h>
#include <wil/resource.h>
#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <limits>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// Export D3D12 Agility SDK configuration symbols from executables linking splat_transform_core.
extern "C" {
__declspec(dllexport) extern const UINT D3D12SDKVersion = D3D12_SDK_VERSION; // NOLINT
__declspec(dllexport) extern const char* D3D12SDKPath = ".\\D3D12\\";        // NOLINT
}

namespace splat_transform::gpu {
namespace d3d12 {
namespace {
constexpr size_t D3D12_STORAGE_BUFFER_LIMIT = static_cast<size_t>(2) * 1024 * 1024 * 1024;
constexpr size_t D3D12_BUFFER_OFFSET_ALIGNMENT = 16;
// 16 root SRV/UAV descriptors (32 DWORDs) + 128 bytes of root constants (32 DWORDs) = 64 DWORDs.
constexpr uint32_t D3D12_MAX_STORAGE_BINDINGS = 16;
constexpr uint32_t D3D12_MAX_PUSH_CONSTANT_BYTES = 128;
constexpr uint32_t D3D12_SHARED_MEMORY_BYTES = 32768;
constexpr uint32_t D3D12_FILL_GROUP_SIZE = 128;

std::string format_hresult(HRESULT hr) {
    std::ostringstream stream;
    stream << "0x" << std::hex << std::uppercase << std::setw(8) << std::setfill('0') << static_cast<uint32_t>(hr);
    return stream.str();
}

void check_hr(HRESULT hr, std::string_view context) {
    if (FAILED(hr)) {
        const std::string message = std::string(context) + " (" + format_hresult(hr) + ")";
        if (hr == E_OUTOFMEMORY) {
            throw AllocationFailure(message);
        }
        throw std::runtime_error(message);
    }
}

std::string wide_to_utf8(const wchar_t* text) {
    if (!text || !*text) {
        return {};
    }
    const int needed = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 1) {
        return {};
    }
    std::string result(static_cast<size_t>(needed - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text, -1, result.data(), needed, nullptr, nullptr);
    return result;
}

std::string format_luid(LUID luid) {
    std::array<uint8_t, 8> bytes {};
    std::memcpy(bytes.data(), &luid.LowPart, sizeof(luid.LowPart));
    std::memcpy(bytes.data() + sizeof(luid.LowPart), &luid.HighPart, sizeof(luid.HighPart));
    std::ostringstream stream;
    for (uint8_t byte : bytes) {
        stream << std::hex << std::setw(2) << std::setfill('0') << static_cast<uint32_t>(byte);
    }
    return stream.str();
}

bool env_flag_enabled(const char* name) {
    const char* value = std::getenv(name);
    return value && std::string_view(value) == "1";
}

struct D3d12Runtime {
    using CreateDxgiFactory2Fn = HRESULT(WINAPI*)(UINT, REFIID, void**);

    HMODULE dxgi_module = nullptr;
    HMODULE d3d12_module = nullptr;
    CreateDxgiFactory2Fn create_dxgi_factory2 = nullptr;
    PFN_D3D12_CREATE_DEVICE create_device = nullptr;
    PFN_D3D12_SERIALIZE_ROOT_SIGNATURE serialize_root_signature = nullptr;
    PFN_D3D12_GET_DEBUG_INTERFACE get_debug_interface = nullptr;
};

const D3d12Runtime& load_d3d12_runtime() {
    if (env_flag_enabled("SPLAT_TRANSFORM_DISABLE_D3D12")) {
        throw std::runtime_error("D3D12 runtime (d3d12.dll / dxgi.dll) is unavailable");
    }
    static const D3d12Runtime runtime = []() {
        // Keep dxgi.dll and d3d12.dll loaded for process lifetime so COM objects and Agility SDK stay valid.
        D3d12Runtime loaded {};
        loaded.dxgi_module = LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!loaded.dxgi_module) {
            return loaded;
        }
        loaded.create_dxgi_factory2 = reinterpret_cast<D3d12Runtime::CreateDxgiFactory2Fn>(
            GetProcAddress(loaded.dxgi_module, "CreateDXGIFactory2")
        );
        if (!loaded.create_dxgi_factory2) {
            FreeLibrary(loaded.dxgi_module);
            loaded.dxgi_module = nullptr;
            return loaded;
        }
        loaded.d3d12_module = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!loaded.d3d12_module) {
            FreeLibrary(loaded.dxgi_module);
            loaded.dxgi_module = nullptr;
            loaded.create_dxgi_factory2 = nullptr;
            return loaded;
        }
        loaded.create_device = reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(
            GetProcAddress(loaded.d3d12_module, "D3D12CreateDevice")
        );
        loaded.serialize_root_signature = reinterpret_cast<PFN_D3D12_SERIALIZE_ROOT_SIGNATURE>(
            GetProcAddress(loaded.d3d12_module, "D3D12SerializeRootSignature")
        );
        loaded.get_debug_interface = reinterpret_cast<PFN_D3D12_GET_DEBUG_INTERFACE>(
            GetProcAddress(loaded.d3d12_module, "D3D12GetDebugInterface")
        );
        if (!loaded.create_device || !loaded.serialize_root_signature) {
            FreeLibrary(loaded.d3d12_module);
            FreeLibrary(loaded.dxgi_module);
            return D3d12Runtime {};
        }
        return loaded;
    }();
    if (!runtime.create_dxgi_factory2 || !runtime.create_device || !runtime.serialize_root_signature) {
        throw std::runtime_error("D3D12 runtime (d3d12.dll / dxgi.dll) is unavailable");
    }
    return runtime;
}

struct AdapterEntry {
    wil::com_ptr<IDXGIAdapter1> adapter;
    wil::com_ptr<ID3D12Device10> device;
    D3D_FEATURE_LEVEL feature_level;
    DeviceInfo info;
};

struct DeviceFeatures {
    bool supported = false;
    bool unified_memory = false;
};

DeviceFeatures query_device_features(ID3D12Device* device, const DXGI_ADAPTER_DESC1& desc) {
    D3D12_FEATURE_DATA_SHADER_MODEL shader_model { D3D_SHADER_MODEL_6_0 };
    if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &shader_model, sizeof(shader_model))) ||
        shader_model.HighestShaderModel < D3D_SHADER_MODEL_6_0) {
        return {};
    }
    D3D12_FEATURE_DATA_D3D12_OPTIONS1 options1 {};
    if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &options1, sizeof(options1))) ||
        options1.WaveOps != TRUE || options1.WaveLaneCountMin < 4) {
        return {};
    }
    D3D12_FEATURE_DATA_D3D12_OPTIONS12 options12 {};
    if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12, &options12, sizeof(options12))) ||
        options12.EnhancedBarriersSupported != TRUE) {
        return {};
    }
    D3D12_FEATURE_DATA_ARCHITECTURE1 arch1 {};
    arch1.NodeIndex = 0;
    const bool has_arch1 =
        SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE1, &arch1, sizeof(arch1)));
    const bool unified_memory = (has_arch1 && arch1.UMA == TRUE) || ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0);
    return {
        .supported = true,
        .unified_memory = unified_memory,
    };
}

struct ProbedAdapter {
    D3D_FEATURE_LEVEL feature_level = static_cast<D3D_FEATURE_LEVEL>(0);
    wil::com_ptr<ID3D12Device10> device;
    bool unified_memory = false;
};

ProbedAdapter probe_adapter(const D3d12Runtime& runtime, IDXGIAdapter1* adapter, const DXGI_ADAPTER_DESC1& desc) {
    constexpr std::array<D3D_FEATURE_LEVEL, 3> LEVELS {
        D3D_FEATURE_LEVEL_12_2,
        D3D_FEATURE_LEVEL_12_1,
        D3D_FEATURE_LEVEL_12_0,
    };
    for (const auto level : LEVELS) {
        wil::com_ptr<ID3D12Device10> device;
        if (SUCCEEDED(runtime.create_device(adapter, level, IID_PPV_ARGS(device.put())))) {
            const auto features = query_device_features(device.get(), desc);
            if (features.supported) {
                return {
                    .feature_level = level,
                    .device = std::move(device),
                    .unified_memory = features.unified_memory,
                };
            }
            return {};
        }
    }
    return {};
}

bool try_append_adapter(
    const D3d12Runtime& runtime,
    wil::com_ptr<IDXGIAdapter1> adapter,
    const DXGI_ADAPTER_DESC1& desc,
    std::string uuid,
    std::optional<uint32_t> target_index,
    std::vector<AdapterEntry>& adapters
) {
    auto probed = probe_adapter(runtime, adapter.get(), desc);
    if (probed.feature_level == static_cast<D3D_FEATURE_LEVEL>(0)) {
        return false;
    }
    DeviceInfo info {
        .name = wide_to_utf8(desc.Description),
        .api = ApiType::D3D12,
        .api_version = static_cast<uint32_t>(probed.feature_level),
        .vendor_id = desc.VendorId,
        .device_id = desc.DeviceId,
        .uuid = std::move(uuid),
        .unified_memory = probed.unified_memory,
    };
    const bool keep_device = target_index.has_value() && adapters.size() == *target_index;
    adapters.push_back(
        { std::move(adapter), keep_device ? std::move(probed.device) : nullptr, probed.feature_level, std::move(info) }
    );
    return keep_device;
}

std::vector<AdapterEntry> enumerate_adapters(std::optional<uint32_t> target_index = std::nullopt) {
    const auto& runtime = load_d3d12_runtime();
    wil::com_ptr<IDXGIFactory4> factory4;
    check_hr(runtime.create_dxgi_factory2(0, IID_PPV_ARGS(factory4.put())), "Cannot create DXGI factory");
    auto factory6 = factory4.try_query<IDXGIFactory6>();

    std::vector<AdapterEntry> adapters;
    for (UINT i = 0;; ++i) {
        wil::com_ptr<IDXGIAdapter1> adapter;
        const HRESULT hr =
            factory6
                ? factory6->EnumAdapterByGpuPreference(
                      i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(adapter.put())
                  )
                : factory4->EnumAdapters1(i, adapter.put());
        if (hr == DXGI_ERROR_NOT_FOUND) {
            break;
        }
        check_hr(hr, "Cannot enumerate DXGI adapters");

        DXGI_ADAPTER_DESC1 desc {};
        check_hr(adapter->GetDesc1(&desc), "Cannot query DXGI adapter description");
        if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) {
            continue;
        }
        if (try_append_adapter(
                runtime, std::move(adapter), desc, format_luid(desc.AdapterLuid), target_index, adapters
            )) {
            return adapters;
        }
    }
    if (env_flag_enabled("SPLAT_TRANSFORM_D3D12_WARP")) {
        wil::com_ptr<IDXGIAdapter1> warp;
        if (SUCCEEDED(factory4->EnumWarpAdapter(IID_PPV_ARGS(warp.put())))) {
            DXGI_ADAPTER_DESC1 desc {};
            if (SUCCEEDED(warp->GetDesc1(&desc))) {
                auto uuid = format_luid(desc.AdapterLuid);
                const bool duplicate = std::ranges::any_of(adapters, [&](const AdapterEntry& entry) {
                    return entry.info.uuid == uuid;
                });
                if (!duplicate) {
                    try_append_adapter(runtime, std::move(warp), desc, std::move(uuid), target_index, adapters);
                }
            }
        }
    }
    return adapters;
}

bool matches_constants(
    std::span<const SpecializationConstant> lhs, std::span<const SpecializationConstant> rhs
) {
    if (lhs.size() != rhs.size()) {
        return false;
    }
    for (const auto& entry : lhs) {
        if (std::ranges::find(rhs, entry) == rhs.end()) {
            return false;
        }
    }
    return true;
}

std::span<const std::byte> select_dxil(const ComputeShader& description) {
    if (description.entry_point != "main") {
        throw std::runtime_error(
            "D3D12 shader '" + description.name + "' requires entry point 'main', got '" + description.entry_point + "'"
        );
    }
    const auto* payload = description.code.find(ShaderFormat::Dxil);
    if (!payload) {
        throw std::runtime_error("Shader '" + description.name + "' does not contain a DXIL payload");
    }
    if (description.constants.empty()) {
        if (payload->bytes.empty()) {
            throw std::runtime_error("Shader '" + description.name + "' has an empty default DXIL payload");
        }
        return payload->bytes;
    }
    for (const auto& variant : payload->variants) {
        if (matches_constants(variant.constants, description.constants)) {
            if (variant.bytes.empty()) {
                throw std::runtime_error("Shader '" + description.name + "' matched an empty DXIL variant");
            }
            return variant.bytes;
        }
    }
    throw std::runtime_error(
        "Shader '" + description.name + "' has no precompiled DXIL variant for the requested specialization constants"
    );
}

wil::com_ptr<ID3D12RootSignature> create_root_signature(
    ID3D12Device* device, std::span<const BufferAccess> bindings, uint32_t push_constant_bytes
) {
    std::vector<D3D12_ROOT_PARAMETER> parameters;
    parameters.reserve(bindings.size() + (push_constant_bytes ? 1 : 0));
    for (uint32_t i = 0; i < bindings.size(); ++i) {
        D3D12_ROOT_PARAMETER parameter {};
        parameter.ParameterType = bindings[i] == BufferAccess::Read ? D3D12_ROOT_PARAMETER_TYPE_SRV
                                                                    : D3D12_ROOT_PARAMETER_TYPE_UAV;
        parameter.Descriptor.ShaderRegister = i;
        parameter.Descriptor.RegisterSpace = 0;
        parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        parameters.push_back(parameter);
    }
    if (push_constant_bytes) {
        D3D12_ROOT_PARAMETER parameter {};
        parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        parameter.Constants.ShaderRegister = 0;
        parameter.Constants.RegisterSpace = 0;
        parameter.Constants.Num32BitValues = push_constant_bytes / 4;
        parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        parameters.push_back(parameter);
    }

    D3D12_ROOT_SIGNATURE_DESC desc {};
    desc.NumParameters = static_cast<UINT>(parameters.size());
    desc.pParameters = parameters.empty() ? nullptr : parameters.data();
    desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

    const auto& runtime = load_d3d12_runtime();
    wil::com_ptr<ID3DBlob> serialized;
    wil::com_ptr<ID3DBlob> errors;
    const HRESULT hr =
        runtime.serialize_root_signature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, serialized.put(), errors.put());
    if (FAILED(hr)) {
        std::string detail;
        if (errors && errors->GetBufferPointer() && errors->GetBufferSize()) {
            detail = ": " + std::string(static_cast<const char*>(errors->GetBufferPointer()), errors->GetBufferSize());
        }
        check_hr(hr, "Cannot serialize D3D12 root signature" + detail);
    }
    wil::com_ptr<ID3D12RootSignature> signature;
    check_hr(
        device->CreateRootSignature(
            0, serialized->GetBufferPointer(), serialized->GetBufferSize(), IID_PPV_ARGS(signature.put())
        ),
        "Cannot create D3D12 root signature"
    );
    return signature;
}

wil::com_ptr<ID3D12PipelineState> create_compute_pso(
    ID3D12Device* device, ID3D12RootSignature* signature, std::span<const std::byte> dxil
) {
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc {};
    desc.pRootSignature = signature;
    desc.CS.pShaderBytecode = dxil.data();
    desc.CS.BytecodeLength = dxil.size();
    wil::com_ptr<ID3D12PipelineState> pso;
    check_hr(device->CreateComputePipelineState(&desc, IID_PPV_ARGS(pso.put())), "Cannot create D3D12 compute pipeline");
    return pso;
}
} // namespace

Device::Device(uint32_t index) {
    const auto& runtime = load_d3d12_runtime();
    const bool debug_enabled = env_flag_enabled("SPLAT_TRANSFORM_D3D12_DEBUG");
    if (debug_enabled && runtime.get_debug_interface) {
        wil::com_ptr<ID3D12Debug> debug;
        if (SUCCEEDED(runtime.get_debug_interface(IID_PPV_ARGS(debug.put())))) {
            debug->EnableDebugLayer();
            utility::logger().info("D3D12 debug layer enabled");
        }
    }
    auto adapters = enumerate_adapters(index);
    if (index >= adapters.size()) {
        throw std::runtime_error("D3D12 device index is unavailable; run list:gpu to select a D3D12 device");
    }
    auto& selected = adapters[index];
    this->adapter_ = std::move(selected.adapter);
    this->device_ = std::move(selected.device);
    this->info_ = selected.info;

    if (debug_enabled) {
        if (const auto info_queue = this->device_.try_query<ID3D12InfoQueue1>()) {
            DWORD cookie = 0;
            if (SUCCEEDED(info_queue->RegisterMessageCallback(
                    [](D3D12_MESSAGE_CATEGORY, D3D12_MESSAGE_SEVERITY severity, D3D12_MESSAGE_ID id, LPCSTR description,
                        void*) {
                        if (severity == D3D12_MESSAGE_SEVERITY_CORRUPTION || severity == D3D12_MESSAGE_SEVERITY_ERROR) {
                            utility::logger().error("D3D12 validation [", static_cast<int32_t>(id), "]: ", description);
                        } else if (severity == D3D12_MESSAGE_SEVERITY_WARNING) {
                            utility::logger().warn("D3D12 validation [", static_cast<int32_t>(id), "]: ", description);
                        }
                    },
                    D3D12_MESSAGE_CALLBACK_FLAG_NONE, nullptr, &cookie
                ))) {
                this->callback_cookie_ = cookie;
            }
            info_queue->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_CORRUPTION, TRUE);
            info_queue->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_ERROR, TRUE);
        }
    }

    utility::logger().info(
        "D3D12 device: ", selected.info.name, " vendor=", selected.info.vendor_id, " device=", selected.info.device_id,
        " uuid=", selected.info.uuid, " agility_sdk=", D3D12_SDK_VERSION, " enhanced_barriers=1"
    );

    D3D12_COMMAND_QUEUE_DESC queue_desc {};
    queue_desc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
    queue_desc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
    queue_desc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
    check_hr(
        this->device_->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(this->queue_.put())),
        "Cannot create D3D12 compute queue"
    );

    D3D12MA::ALLOCATOR_DESC allocator_desc {};
    allocator_desc.pDevice = this->device_.get();
    allocator_desc.pAdapter = this->adapter_.get();
    allocator_desc.PreferredBlockSize = 64 * 1024 * 1024;
    check_hr(
        D3D12MA::CreateAllocator(&allocator_desc, this->allocator_.put()), "Cannot initialize D3D12 memory allocator"
    );

    const auto* fill_payload = shaders::fill_buffer.find(ShaderFormat::Dxil);
    if (!fill_payload || fill_payload->bytes.empty()) {
        throw std::runtime_error("Built-in fill_buffer shader is missing its DXIL payload");
    }
    const std::array<BufferAccess, 1> fill_bindings { BufferAccess::ReadWrite };
    this->fill_root_signature_ = create_root_signature(this->device_.get(), fill_bindings, 16);
    this->fill_pso_ = create_compute_pso(this->device_.get(), this->fill_root_signature_.get(), fill_payload->bytes);
}

Device::~Device() {
    if (this->callback_cookie_ != 0 && this->device_) {
        if (const auto info_queue = this->device_.try_query<ID3D12InfoQueue1>()) {
            info_queue->UnregisterMessageCallback(this->callback_cookie_);
        }
        this->callback_cookie_ = 0;
    }
}

ComputeLimits Device::limits() const {
    return {
        D3D12_STORAGE_BUFFER_LIMIT,
        D3D12_BUFFER_OFFSET_ALIGNMENT,
        D3D12_MAX_STORAGE_BINDINGS,
        D3D12_MAX_PUSH_CONSTANT_BYTES,
        D3D12_SHARED_MEMORY_BYTES,
        { D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION, D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION,
            D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION },
        { D3D12_CS_THREAD_GROUP_MAX_X, D3D12_CS_THREAD_GROUP_MAX_Y, D3D12_CS_THREAD_GROUP_MAX_Z },
        D3D12_CS_THREAD_GROUP_MAX_THREADS_PER_GROUP,
    };
}

MemoryInfo Device::memory_info() const {
    D3D12MA::Budget local {};
    this->allocator_->GetBudget(&local, nullptr);
    const size_t available_bytes =
        local.BudgetBytes > local.UsageBytes ? static_cast<size_t>(local.BudgetBytes - local.UsageBytes) : 0;
    return {
        .budget_bytes = static_cast<size_t>(local.BudgetBytes),
        .used_bytes = static_cast<size_t>(local.UsageBytes),
        .available_bytes = available_bytes,
        .unified_memory = this->info_.unified_memory,
    };
}

size_t Device::allocation_bytes() const {
    D3D12MA::TotalStatistics stats {};
    this->allocator_->CalculateStatistics(&stats);
    return static_cast<size_t>(stats.Total.Stats.AllocationBytes);
}

Buffer::Buffer(D3D12MA::Allocator* allocator, size_t size, BufferMemory memory, bool within_budget) : memory_(memory) {
    D3D12MA::ALLOCATION_DESC alloc_desc {};
    alloc_desc.HeapType = memory == BufferMemory::Device   ? D3D12_HEAP_TYPE_DEFAULT
                          : memory == BufferMemory::Upload ? D3D12_HEAP_TYPE_UPLOAD
                                                           : D3D12_HEAP_TYPE_READBACK;
    if (within_budget) {
        alloc_desc.Flags |= D3D12MA::ALLOCATION_FLAG_WITHIN_BUDGET;
    }

    D3D12_RESOURCE_DESC1 resource_desc {};
    resource_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    resource_desc.Alignment = 0;
    resource_desc.Width = size;
    resource_desc.Height = 1;
    resource_desc.DepthOrArraySize = 1;
    resource_desc.MipLevels = 1;
    resource_desc.Format = DXGI_FORMAT_UNKNOWN;
    resource_desc.SampleDesc.Count = 1;
    resource_desc.SampleDesc.Quality = 0;
    resource_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    resource_desc.Flags =
        memory == BufferMemory::Device ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;

    check_hr(
        allocator->CreateResource3(
            &alloc_desc, &resource_desc, D3D12_BARRIER_LAYOUT_UNDEFINED, nullptr, 0, nullptr, this->allocation_.put(),
            IID_PPV_ARGS(this->resource_.put())
        ),
        "D3D12 buffer allocation failed"
    );

    if (memory != BufferMemory::Device) {
        void* pointer = nullptr;
        const D3D12_RANGE read_range { 0, 0 };
        const D3D12_RANGE* range = memory == BufferMemory::Upload ? &read_range : nullptr;
        check_hr(this->resource_->Map(0, range, &pointer), "D3D12 buffer map failed");
        this->mapped_ = static_cast<std::byte*>(pointer);
    }
}

Buffer::~Buffer() {
    if (this->resource_ && this->mapped_) {
        const D3D12_RANGE written_range { 0, 0 };
        const D3D12_RANGE* range = this->memory_ == BufferMemory::Readback ? &written_range : nullptr;
        this->resource_->Unmap(0, range);
        this->mapped_ = nullptr;
    }
    this->resource_.reset();
    this->allocation_.reset();
}

std::byte* Buffer::mapped_data() { return this->mapped_; }
void Buffer::flush() {}
void Buffer::invalidate() {}

std::unique_ptr<detail::BackendBuffer> Device::create_buffer(size_t size, BufferMemory memory, bool within_budget) {
    return std::make_unique<Buffer>(this->allocator_.get(), size, memory, within_budget);
}

std::unique_ptr<detail::BackendPipeline> Device::create_pipeline(const ComputeShader& description) {
    const auto dxil = select_dxil(description);
    auto pipeline = std::make_unique<Pipeline>();
    pipeline->bindings = description.bindings;
    pipeline->root_signature =
        create_root_signature(this->device_.get(), description.bindings, description.push_constant_bytes);
    pipeline->pso = create_compute_pso(this->device_.get(), pipeline->root_signature.get(), dxil);
    return pipeline;
}

struct DescriptorTable final : detail::BackendDescriptorTable {
    struct Binding {
        Buffer* buffer;
        size_t offset;
        BufferAccess access;
    };
    std::vector<Binding> bindings;
};

std::unique_ptr<detail::BackendDescriptorTable> Device::create_descriptor_table(
    detail::BackendPipeline& base, std::span<const detail::BackendRange> buffers
) {
    const auto& pipeline = static_cast<Pipeline&>(base);
    auto table = std::make_unique<DescriptorTable>();
    table->bindings.reserve(buffers.size());
    for (size_t i = 0; i < buffers.size(); ++i) {
        table->bindings.push_back(
            { static_cast<Buffer*>(buffers[i].buffer), buffers[i].offset, pipeline.bindings[i] }
        );
    }
    return table;
}

class Commands final : public detail::BackendCommands {
public:
    explicit Commands(Device& device) : context_(device) {
        check_hr(
            this->context_.device_->CreateCommandAllocator(
                D3D12_COMMAND_LIST_TYPE_COMPUTE, IID_PPV_ARGS(this->allocator_.put())
            ),
            "Cannot create D3D12 command allocator"
        );
        check_hr(
            this->context_.device_->CreateCommandList(
                0, D3D12_COMMAND_LIST_TYPE_COMPUTE, this->allocator_.get(), nullptr, IID_PPV_ARGS(this->list_.put())
            ),
            "Cannot create D3D12 command list"
        );
        check_hr(this->list_->Close(), "Cannot close initial D3D12 command list");
    }

    ID3D12GraphicsCommandList* handle() const { return this->list_.get(); }

    void reset() override {
        if (this->open_) {
            this->list_->Close();
            this->open_ = false;
        }
        check_hr(this->allocator_->Reset(), "D3D12 command allocator reset failed");
        this->pipeline_ = nullptr;
        this->table_ = nullptr;
        this->push_size_ = 0;
        this->pipeline_dirty_ = true;
        this->table_dirty_ = true;
        this->push_dirty_ = false;
    }

    void begin() override {
        check_hr(this->list_->Reset(this->allocator_.get(), nullptr), "D3D12 command list reset failed");
        this->open_ = true;
        this->pipeline_ = nullptr;
        this->table_ = nullptr;
        this->push_size_ = 0;
        this->pipeline_dirty_ = true;
        this->table_dirty_ = true;
        this->push_dirty_ = false;
    }

    void copy(const detail::BackendRange& source, const detail::BackendRange& destination) override {
        auto& src = *static_cast<Buffer*>(source.buffer);
        auto& dst = *static_cast<Buffer*>(destination.buffer);
        this->barrier(
            D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_ACCESS_COPY_SOURCE | D3D12_BARRIER_ACCESS_COPY_DEST
        );
        this->list_->CopyBufferRegion(dst.handle(), destination.offset, src.handle(), source.offset, source.size);
    }

    void fill(const detail::BackendRange& range, uint32_t value) override {
        const uint64_t word_count = range.size / 4;
        if (word_count == 0) {
            return;
        }
        const size_t base_offset = range.offset & ~size_t { 15 };
        const uint32_t word_offset = static_cast<uint32_t>((range.offset & size_t { 15 }) / 4);
        if (word_count > D3D12_STORAGE_BUFFER_LIMIT / 4 - word_offset) {
            throw std::out_of_range("D3D12 fill range exceeds storage buffer UAV limit");
        }

        auto& target = *static_cast<Buffer*>(range.buffer);
        this->barrier(D3D12_BARRIER_SYNC_COMPUTE_SHADING, D3D12_BARRIER_ACCESS_UNORDERED_ACCESS);

        const uint64_t total_groups = 1 + (word_count - 1) / D3D12_FILL_GROUP_SIZE;
        const uint32_t groups_x = static_cast<uint32_t>(
            std::min<uint64_t>(total_groups, D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION)
        );
        const uint32_t groups_y = static_cast<uint32_t>(1 + (total_groups - 1) / groups_x);
        const std::array<uint32_t, 4> params {
            word_offset,
            static_cast<uint32_t>(word_count),
            groups_x,
            value,
        };

        this->list_->SetComputeRootSignature(this->context_.fill_root_signature_.get());
        this->list_->SetPipelineState(this->context_.fill_pso_.get());
        this->list_->SetComputeRootUnorderedAccessView(0, target.gpu_address() + base_offset);
        this->list_->SetComputeRoot32BitConstants(1, static_cast<UINT>(params.size()), params.data(), 0);
        this->list_->Dispatch(groups_x, groups_y, 1);

        // Internal fill shader replaced the active root signature and PSO; restore caller bindings before next dispatch.
        this->pipeline_dirty_ = true;
        this->table_dirty_ = true;
        this->push_dirty_ = this->push_size_ != 0;
    }

    void bind_pipeline(detail::BackendPipeline& base) override {
        this->pipeline_ = &static_cast<Pipeline&>(base);
        this->table_ = nullptr;
        this->push_size_ = 0;
        this->pipeline_dirty_ = true;
        this->table_dirty_ = true;
        this->push_dirty_ = false;
    }

    void bind_descriptor_table(detail::BackendDescriptorTable& base) override {
        this->table_ = &static_cast<DescriptorTable&>(base);
        this->table_dirty_ = true;
    }

    void push_constants(std::span<const std::byte> push) override {
        this->push_size_ = push.size();
        if (!push.empty()) {
            std::memcpy(this->push_.data(), push.data(), push.size());
        }
        this->push_dirty_ = true;
    }

    void dispatch(std::array<uint32_t, 3> groups) override {
        this->barrier(
            D3D12_BARRIER_SYNC_COMPUTE_SHADING,
            D3D12_BARRIER_ACCESS_SHADER_RESOURCE | D3D12_BARRIER_ACCESS_UNORDERED_ACCESS
        );

        if (this->pipeline_dirty_) {
            this->list_->SetComputeRootSignature(this->pipeline_->root_signature.get());
            this->list_->SetPipelineState(this->pipeline_->pso.get());
            this->pipeline_dirty_ = false;
            this->table_dirty_ = true;
            this->push_dirty_ = this->push_size_ != 0;
        }
        if (this->table_dirty_ && this->table_) {
            for (uint32_t i = 0; i < this->table_->bindings.size(); ++i) {
                const auto& binding = this->table_->bindings[i];
                const D3D12_GPU_VIRTUAL_ADDRESS address = binding.buffer->gpu_address() + binding.offset;
                if (binding.access == BufferAccess::Read) {
                    this->list_->SetComputeRootShaderResourceView(i, address);
                } else {
                    this->list_->SetComputeRootUnorderedAccessView(i, address);
                }
            }
            this->table_dirty_ = false;
        }
        if (this->push_dirty_ && this->push_size_) {
            this->list_->SetComputeRoot32BitConstants(
                static_cast<UINT>(this->pipeline_->bindings.size()), static_cast<UINT>(this->push_size_ / 4),
                this->push_.data(), 0
            );
            this->push_dirty_ = false;
        }
        this->list_->Dispatch(groups[0], groups[1], groups[2]);
    }

    void end() override {
        check_hr(this->list_->Close(), "D3D12 command list close failed");
        this->open_ = false;
    }

private:
    void barrier(D3D12_BARRIER_SYNC sync_after, D3D12_BARRIER_ACCESS access_after) {
        // Cover read/write hazards across repeated lists and queue submissions without per-resource state tracking.
        const D3D12_GLOBAL_BARRIER global {
            .SyncBefore = D3D12_BARRIER_SYNC_COMPUTE_SHADING | D3D12_BARRIER_SYNC_COPY,
            .SyncAfter = sync_after,
            .AccessBefore = D3D12_BARRIER_ACCESS_SHADER_RESOURCE | D3D12_BARRIER_ACCESS_UNORDERED_ACCESS |
                            D3D12_BARRIER_ACCESS_COPY_SOURCE | D3D12_BARRIER_ACCESS_COPY_DEST,
            .AccessAfter = access_after,
        };
        const D3D12_BARRIER_GROUP group {
            .Type = D3D12_BARRIER_TYPE_GLOBAL,
            .NumBarriers = 1,
            .pGlobalBarriers = &global,
        };
        this->list_->Barrier(1, &group);
    }

    Device& context_;
    wil::com_ptr<ID3D12CommandAllocator> allocator_;
    wil::com_ptr<ID3D12GraphicsCommandList7> list_;
    Pipeline* pipeline_ = nullptr;
    DescriptorTable* table_ = nullptr;
    std::array<std::byte, D3D12_MAX_PUSH_CONSTANT_BYTES> push_ {};
    size_t push_size_ = 0;
    bool open_ = false;
    bool pipeline_dirty_ = true;
    bool table_dirty_ = true;
    bool push_dirty_ = false;
};

class Fence final : public detail::BackendFence {
public:
    Fence(ID3D12Device* device, uint64_t initial_value) : device_(device) {
        check_hr(
            this->device_->CreateFence(initial_value, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(this->fence_.put())),
            "Cannot create D3D12 fence"
        );
        this->event_.create(wil::EventOptions::None);
    }
    ~Fence() override = default;
    ID3D12Fence* handle() const { return this->fence_.get(); }
    HANDLE event() const { return this->event_.get(); }
    bool wait() const { return this->event_.wait(); }
    uint64_t completed_value() const override {
        const uint64_t value = this->fence_->GetCompletedValue();
        // ID3D12Fence::GetCompletedValue returns UINT64_MAX on device removal as well as
        // when the timeline reaches UINT64_MAX legitimately; disambiguate via device state.
        if (value == std::numeric_limits<uint64_t>::max()) {
            const HRESULT reason = this->device_->GetDeviceRemovedReason();
            if (FAILED(reason)) {
                throw std::runtime_error("D3D12 device lost (" + format_hresult(reason) + ")");
            }
        }
        return value;
    }

private:
    ID3D12Device* device_ = nullptr;
    wil::com_ptr<ID3D12Fence> fence_;
    wil::unique_event event_;
};

class Queue final : public detail::BackendQueue {
public:
    explicit Queue(Device& device) : context_(device), idle_fence_(device.device_.get(), 0) {}

    void submit(detail::BackendCommands& commands, detail::BackendFence& fence, uint64_t value) override {
        ID3D12CommandList* list = static_cast<Commands&>(commands).handle();
        this->context_.queue_->ExecuteCommandLists(1, &list);
        check_hr(
            this->context_.queue_->Signal(static_cast<Fence&>(fence).handle(), value), "D3D12 fence signal failed"
        );
    }

    void wait_cpu(detail::BackendFence& base, uint64_t value) override {
        const auto& fence = static_cast<Fence&>(base);
        if (fence.completed_value() >= value) {
            return;
        }
        check_hr(fence.handle()->SetEventOnCompletion(value, fence.event()), "D3D12 fence event registration failed");
        if (!fence.wait()) {
            throw std::runtime_error("D3D12 fence CPU wait failed");
        }
        if (fence.completed_value() < value) {
            throw std::runtime_error("D3D12 fence CPU wait returned before target value");
        }
    }

    void wait_cpu() override {
        const uint64_t target = ++this->idle_value_;
        check_hr(this->context_.queue_->Signal(this->idle_fence_.handle(), target), "D3D12 queue drain signal failed");
        this->wait_cpu(this->idle_fence_, target);
    }

private:
    Device& context_;
    Fence idle_fence_;
    uint64_t idle_value_ = 0;
};

std::unique_ptr<detail::BackendCommands> Device::create_commands() { return std::make_unique<Commands>(*this); }
std::unique_ptr<detail::BackendQueue> Device::create_queue() { return std::make_unique<Queue>(*this); }
std::unique_ptr<detail::BackendFence> Device::create_fence(uint64_t initial_value) {
    return std::make_unique<Fence>(this->device_.get(), initial_value);
}
} // namespace d3d12

namespace detail {
std::unique_ptr<BackendDevice> create_d3d12_device(uint32_t index) { return std::make_unique<d3d12::Device>(index); }
std::vector<DeviceInfo> enumerate_d3d12_devices() {
    auto adapters = d3d12::enumerate_adapters();
    std::vector<DeviceInfo> result;
    result.reserve(adapters.size());
    for (auto& adapter : adapters) {
        result.push_back(std::move(adapter.info));
    }
    return result;
}
} // namespace detail
} // namespace splat_transform::gpu
