module;
#define VMA_IMPLEMENTATION
#include <vk_mem_alloc.h>
#include <vulkan/vulkan_raii.hpp>

export module splat_transform.gpu.vulkan;

import std;
import splat_transform.utility;
import splat_transform.gpu.backend;

namespace splat_transform::gpu::vulkan {

bool out_of_memory(VkResult result) {
    return result == VK_ERROR_OUT_OF_DEVICE_MEMORY || result == VK_ERROR_OUT_OF_HOST_MEMORY ||
           result == VK_ERROR_MEMORY_MAP_FAILED;
}

[[noreturn]] void rethrow_resource_error(const vk::SystemError& error) {
    if (out_of_memory(static_cast<VkResult>(error.code().value()))) {
        throw AllocationFailure(error.what());
    }
    throw;
}

vk::raii::Instance create_instance(vk::raii::Context& context) {
    if (context.enumerateInstanceVersion() < VK_API_VERSION_1_2) {
        throw std::runtime_error("Vulkan 1.2 or newer is required");
    }
    std::vector<const char*> extensions;
    vk::InstanceCreateFlags flags {};
    for (const auto& extension : context.enumerateInstanceExtensionProperties()) {
        if (std::string_view(extension.extensionName.data()) == VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME) {
            extensions.push_back(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
            flags |= vk::InstanceCreateFlagBits::eEnumeratePortabilityKHR;
        }
    }
    vk::ApplicationInfo application("splat-transform", 1, "splat-transform", 1, VK_API_VERSION_1_2);
    vk::InstanceCreateInfo info;
    info.setFlags(flags).setPApplicationInfo(&application).setPEnabledExtensionNames(extensions);
    return context.createInstance(info);
}

struct AdapterEntry {
    vk::raii::PhysicalDevice physical { nullptr };
    DeviceInfo info {};
    vk::PhysicalDeviceLimits limits {};
    size_t storage_limit = 0;
    uint32_t compute_family = 0;
};

std::optional<AdapterEntry> probe_physical_device(vk::raii::PhysicalDevice physical) {
    if (physical.getProperties().apiVersion < VK_API_VERSION_1_2) {
        return std::nullopt;
    }
    const auto families = physical.getQueueFamilyProperties();
    const auto found = std::ranges::find_if(families, [](const auto& family) {
        return family.queueCount && static_cast<bool>(family.queueFlags & vk::QueueFlagBits::eCompute);
    });
    if (found == families.end()) {
        return std::nullopt;
    }
    const uint32_t compute_family = static_cast<uint32_t>(found - families.begin());

    constexpr vk::SubgroupFeatureFlags REQUIRED_SUBGROUP_OPS =
        vk::SubgroupFeatureFlagBits::eBasic | vk::SubgroupFeatureFlagBits::eVote |
        vk::SubgroupFeatureFlagBits::eArithmetic | vk::SubgroupFeatureFlagBits::eBallot;
    const auto properties = physical.getProperties2<
        vk::PhysicalDeviceProperties2,
        vk::PhysicalDeviceIDProperties,
        vk::PhysicalDeviceSubgroupProperties,
        vk::PhysicalDeviceMaintenance3Properties>();
    const auto& subgroup = properties.get<vk::PhysicalDeviceSubgroupProperties>();
    if (subgroup.subgroupSize < 4 ||
        !static_cast<bool>(subgroup.supportedStages & vk::ShaderStageFlagBits::eCompute) ||
        (subgroup.supportedOperations & REQUIRED_SUBGROUP_OPS) != REQUIRED_SUBGROUP_OPS) {
        return std::nullopt;
    }

    const auto features =
        physical.getFeatures2<vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceTimelineSemaphoreFeatures>();
    if (!features.get<vk::PhysicalDeviceTimelineSemaphoreFeatures>().timelineSemaphore) {
        return std::nullopt;
    }

    const auto& base = properties.get<vk::PhysicalDeviceProperties2>().properties;
    const size_t storage_limit = static_cast<size_t>(std::min<uint64_t>(
        base.limits.maxStorageBufferRange,
        properties.get<vk::PhysicalDeviceMaintenance3Properties>().maxMemoryAllocationSize
    ));
    const auto memory_properties = physical.getMemoryProperties();
    bool has_non_device_local_heap = false;
    for (uint32_t i = 0; i < memory_properties.memoryHeapCount; ++i) {
        const auto& heap = memory_properties.memoryHeaps[i];
        if (heap.size > 0 && !(heap.flags & vk::MemoryHeapFlagBits::eDeviceLocal)) {
            has_non_device_local_heap = true;
            break;
        }
    }
    using enum vk::PhysicalDeviceType;
    const auto device_type = base.deviceType;
    const bool unified_memory =
        (device_type != eDiscreteGpu) &&
        (device_type == eIntegratedGpu || device_type == eCpu || device_type == eVirtualGpu ||
            !has_non_device_local_heap);
    std::string uuid;
    uuid.reserve(32);
    for (const auto byte : properties.get<vk::PhysicalDeviceIDProperties>().deviceUUID) {
        std::format_to(std::back_inserter(uuid), "{:02x}", static_cast<uint32_t>(byte));
    }
    return AdapterEntry {
        .physical = std::move(physical),
        .info = {
            .name = base.deviceName.data(),
            .api = ApiType::Vulkan,
            .api_version = base.apiVersion,
            .vendor_id = base.vendorID,
            .device_id = base.deviceID,
            .uuid = std::move(uuid),
            .unified_memory = unified_memory,
        },
        .limits = base.limits,
        .storage_limit = storage_limit,
        .compute_family = compute_family,
    };
}

std::vector<AdapterEntry> enumerate_adapters(const vk::raii::Instance& instance) {
    std::vector<AdapterEntry> result;
    for (auto& device : instance.enumeratePhysicalDevices()) {
        if (auto entry = probe_physical_device(std::move(device))) {
            result.push_back(std::move(*entry));
        }
    }
    return result;
}

class Buffer final : public backend::BackendBuffer {
public:
    Buffer(VmaAllocator allocator, size_t size, BufferMemory memory, bool within_budget) : allocator_(allocator) {
        using enum BufferMemory;
        VkBufferCreateInfo info {};
        info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        info.size = size;
        info.usage =
            memory == Device
                ? VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                      VK_BUFFER_USAGE_TRANSFER_DST_BIT
            : memory == Upload ? VK_BUFFER_USAGE_TRANSFER_SRC_BIT
                               : VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        VmaAllocationCreateInfo allocation {};
        allocation.usage = memory == Device ? VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE : VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
        if (memory != Device) {
            allocation.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT |
                               (memory == Upload ? VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT
                                                 : VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT);
        }
        if (within_budget) {
            allocation.flags |= VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT;
        }
        const auto status =
            vmaCreateBuffer(this->allocator_, &info, &allocation, &this->buffer_, &this->allocation_, &this->info_);
        if (status != VK_SUCCESS) {
            const auto message = "Vulkan allocation failed: " + std::to_string(status);
            if (out_of_memory(status)) {
                throw AllocationFailure(message);
            }
            throw std::runtime_error(message);
        }
    }

    ~Buffer() override { vmaDestroyBuffer(this->allocator_, this->buffer_, this->allocation_); }

    vk::Buffer handle() const { return vk::Buffer(this->buffer_); }
    std::byte* mapped_data() override { return static_cast<std::byte*>(this->info_.pMappedData); }

    void flush() override {
        if (vmaFlushAllocation(this->allocator_, this->allocation_, 0, VK_WHOLE_SIZE) != VK_SUCCESS) {
            throw std::runtime_error("Vulkan upload flush failed");
        }
    }

    void invalidate() override {
        if (vmaInvalidateAllocation(this->allocator_, this->allocation_, 0, VK_WHOLE_SIZE) != VK_SUCCESS) {
            throw std::runtime_error("Vulkan readback invalidate failed");
        }
    }

private:
    VmaAllocator allocator_;
    VkBuffer buffer_ = VK_NULL_HANDLE;
    VmaAllocation allocation_ {};
    VmaAllocationInfo info_ {};
};

struct Pipeline final : backend::BackendPipeline {
    vk::raii::DescriptorSetLayout descriptors { nullptr };
    vk::raii::PipelineLayout layout { nullptr };
    vk::raii::ShaderModule shader { nullptr };
    vk::raii::Pipeline pipeline { nullptr };
};

struct DescriptorTable final : backend::BackendDescriptorTable {
    vk::raii::DescriptorPool pool { nullptr };
    vk::raii::DescriptorSet set { nullptr };
};

class Fence final : public backend::BackendFence {
public:
    Fence(vk::raii::Device& device, uint64_t initial_value) {
        const vk::SemaphoreTypeCreateInfo type(vk::SemaphoreType::eTimeline, initial_value);
        vk::SemaphoreCreateInfo info;
        info.setPNext(&type);
        this->semaphore_ = device.createSemaphore(info);
    }
    vk::Semaphore handle() const { return *this->semaphore_; }
    uint64_t completed_value() const override { return this->semaphore_.getCounterValue(); }

private:
    vk::raii::Semaphore semaphore_ { nullptr };
};

class Commands;
class Queue;

class Device final : public backend::BackendDevice {
public:
    explicit Device(uint32_t index) : instance_(create_instance(this->context_)) {
        auto adapters = enumerate_adapters(this->instance_);
        if (index >= adapters.size()) {
            throw std::runtime_error("Vulkan device index is unavailable; run list:gpu to select a Vulkan device");
        }
        auto& selected = adapters[index];
        this->physical_ = std::move(selected.physical);
        this->info_ = std::move(selected.info);
        this->limits_ = selected.limits;
        this->storage_limit_ = selected.storage_limit;
        this->family_ = selected.compute_family;
        utility::logger().info(
            "Vulkan device: ", this->info_.name, " vendor=", this->info_.vendor_id, " device=", this->info_.device_id,
            " uuid=", this->info_.uuid
        );
        const float priority = 1;
        vk::DeviceQueueCreateInfo queue_info({}, this->family_, 1, &priority);
        std::vector<const char*> extensions;
        for (const auto& extension : this->physical_.enumerateDeviceExtensionProperties()) {
            if (std::string_view(extension.extensionName.data()) == "VK_KHR_portability_subset") {
                extensions.push_back("VK_KHR_portability_subset");
            }
            if (std::string_view(extension.extensionName.data()) == VK_EXT_MEMORY_BUDGET_EXTENSION_NAME) {
                extensions.push_back(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
                this->memory_budget_ = true;
            }
        }
        vk::PhysicalDeviceTimelineSemaphoreFeatures timeline { vk::True };
        vk::DeviceCreateInfo info;
        info.setQueueCreateInfos(queue_info).setPEnabledExtensionNames(extensions).setPNext(&timeline);
        this->device_ = this->physical_.createDevice(info);
        this->queue_ = this->device_.getQueue(this->family_, 0);
        VmaVulkanFunctions functions {};
        functions.vkGetInstanceProcAddr = this->context_.getDispatcher()->vkGetInstanceProcAddr;
        functions.vkGetDeviceProcAddr = this->instance_.getDispatcher()->vkGetDeviceProcAddr;
        VmaAllocatorCreateInfo allocator_info {};
        allocator_info.instance = static_cast<VkInstance>(*this->instance_);
        allocator_info.physicalDevice = static_cast<VkPhysicalDevice>(*this->physical_);
        allocator_info.device = static_cast<VkDevice>(*this->device_);
        allocator_info.vulkanApiVersion = VK_API_VERSION_1_2;
        allocator_info.pVulkanFunctions = &functions;
        if (this->memory_budget_) {
            allocator_info.flags |= VMA_ALLOCATOR_CREATE_EXT_MEMORY_BUDGET_BIT;
        }
        allocator_info.preferredLargeHeapBlockSize = 64 * 1024 * 1024;
        // VMA resolves the remaining Vulkan entry points through the user-provided loader.
        VmaAllocator allocator;
        if (vmaCreateAllocator(&allocator_info, &allocator) != VK_SUCCESS) {
            throw std::runtime_error("Cannot initialize Vulkan memory allocator");
        }
        this->allocator_.reset(allocator);
    }

    ~Device() override = default;

    ComputeLimits limits() const override {
        return {
            this->storage_limit_,
            static_cast<size_t>(this->limits_.minStorageBufferOffsetAlignment),
            std::min(this->limits_.maxPerStageDescriptorStorageBuffers, this->limits_.maxDescriptorSetStorageBuffers),
            this->limits_.maxPushConstantsSize,
            this->limits_.maxComputeSharedMemorySize,
            { this->limits_.maxComputeWorkGroupCount[0], this->limits_.maxComputeWorkGroupCount[1],
                this->limits_.maxComputeWorkGroupCount[2] },
            { this->limits_.maxComputeWorkGroupSize[0], this->limits_.maxComputeWorkGroupSize[1],
                this->limits_.maxComputeWorkGroupSize[2] },
            this->limits_.maxComputeWorkGroupInvocations,
        };
    }

    MemoryInfo memory_info() const override {
        std::array<VmaBudget, VK_MAX_MEMORY_HEAPS> budgets {};
        vmaGetHeapBudgets(this->allocator_.get(), budgets.data());
        const auto properties = this->physical_.getMemoryProperties();
        uint64_t best_budget = 0;
        uint64_t best_usage = 0;
        uint64_t best_available = 0;
        bool found_device_local = false;
        for (uint32_t i = 0; i < properties.memoryHeapCount; ++i) {
            if (properties.memoryHeaps[i].flags & vk::MemoryHeapFlagBits::eDeviceLocal) {
                const uint64_t budget = budgets[i].budget;
                const uint64_t usage = budgets[i].usage;
                const uint64_t available = budget > usage ? budget - usage : 0;
                if (!found_device_local || available > best_available ||
                    (available == best_available && budget > best_budget)) {
                    found_device_local = true;
                    best_budget = budget;
                    best_usage = usage;
                    best_available = available;
                }
            }
        }
        return {
            .budget_bytes = static_cast<size_t>(best_budget),
            .used_bytes = static_cast<size_t>(best_usage),
            .available_bytes = static_cast<size_t>(best_available),
            .unified_memory = this->info_.unified_memory,
        };
    }

    size_t allocation_bytes() const override {
        VmaTotalStatistics statistics {};
        vmaCalculateStatistics(this->allocator_.get(), &statistics);
        return statistics.total.statistics.allocationBytes;
    }

    std::unique_ptr<backend::BackendBuffer> create_buffer(
        size_t size, BufferMemory memory, bool within_budget
    ) override {
        return std::make_unique<Buffer>(this->allocator_.get(), size, memory, within_budget);
    }

    std::unique_ptr<backend::BackendPipeline> create_pipeline(const ComputeShader& description) override try {
        const auto* payload = description.code.find(ShaderFormat::Spirv);
        if (!payload || payload->bytes.empty() || payload->bytes.size() % 4 != 0) {
            throw std::runtime_error("Shader '" + description.name + "' does not contain a valid SPIR-V payload");
        }
        const auto code = payload->bytes;
        std::vector<uint32_t> words(code.size() / 4);
        std::memcpy(words.data(), code.data(), code.size());
        auto pipeline = std::make_unique<Pipeline>();
        std::vector<vk::DescriptorSetLayoutBinding> bindings;
        for (uint32_t i = 0; i < description.bindings.size(); ++i) {
            bindings.emplace_back(i, vk::DescriptorType::eStorageBuffer, 1, vk::ShaderStageFlagBits::eCompute);
        }
        vk::PipelineLayoutCreateInfo layout_info;
        if (!bindings.empty()) {
            pipeline->descriptors =
                this->device_.createDescriptorSetLayout(vk::DescriptorSetLayoutCreateInfo({}, bindings));
            layout_info.setSetLayouts(*pipeline->descriptors);
        }
        const vk::PushConstantRange range(vk::ShaderStageFlagBits::eCompute, 0, description.push_constant_bytes);
        if (description.push_constant_bytes) {
            layout_info.setPushConstantRanges(range);
        }
        pipeline->layout = this->device_.createPipelineLayout(layout_info);
        pipeline->shader = this->device_.createShaderModule(vk::ShaderModuleCreateInfo({}, code.size(), words.data()));
        vk::PipelineShaderStageCreateInfo shader(
            {}, vk::ShaderStageFlagBits::eCompute, *pipeline->shader, description.entry_point.c_str()
        );
        std::vector<vk::SpecializationMapEntry> entries;
        std::vector<uint32_t> values;
        for (const auto& constant : description.constants) {
            entries.emplace_back(
                constant.id, static_cast<uint32_t>(values.size() * sizeof(uint32_t)), sizeof(uint32_t)
            );
            values.push_back(constant.value);
        }
        vk::SpecializationInfo specialization;
        if (!entries.empty()) {
            specialization.setMapEntries(entries).setDataSize(values.size() * sizeof(uint32_t)).setPData(values.data());
            shader.setPSpecializationInfo(&specialization);
        }
        pipeline->pipeline =
            this->device_.createComputePipeline(nullptr, vk::ComputePipelineCreateInfo({}, shader, *pipeline->layout));
        return pipeline;
    } catch (const vk::SystemError& error) {
        rethrow_resource_error(error);
    }

    std::unique_ptr<backend::BackendDescriptorTable> create_descriptor_table(
        backend::BackendPipeline& base, std::span<const backend::BackendRange> buffers
    ) override try {
        auto table = std::make_unique<DescriptorTable>();
        if (buffers.empty()) {
            return table;
        }
        const auto& pipeline = static_cast<Pipeline&>(base);
        const vk::DescriptorPoolSize size(vk::DescriptorType::eStorageBuffer, static_cast<uint32_t>(buffers.size()));
        table->pool = this->device_.createDescriptorPool(
            vk::DescriptorPoolCreateInfo(vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet, 1, size)
        );
        auto sets =
            this->device_.allocateDescriptorSets(vk::DescriptorSetAllocateInfo(*table->pool, *pipeline.descriptors));
        table->set = std::move(sets.front());
        std::vector<vk::DescriptorBufferInfo> infos;
        infos.reserve(buffers.size());
        for (const auto& buffer : buffers) {
            infos.emplace_back(static_cast<Buffer*>(buffer.buffer)->handle(), buffer.offset, buffer.size);
        }
        std::vector<vk::WriteDescriptorSet> writes;
        writes.reserve(infos.size());
        for (const auto [i, info] : std::views::enumerate(infos)) {
            writes.emplace_back(
                *table->set, static_cast<uint32_t>(i), 0, 1, vk::DescriptorType::eStorageBuffer, nullptr, &info
            );
        }
        this->device_.updateDescriptorSets(writes, nullptr);
        return table;
    } catch (const vk::SystemError& error) {
        rethrow_resource_error(error);
    }

    std::unique_ptr<backend::BackendCommands> create_commands() override;
    std::unique_ptr<backend::BackendQueue> create_queue() override;

    std::unique_ptr<backend::BackendFence> create_fence(uint64_t initial_value) override try {
        return std::make_unique<Fence>(this->device_, initial_value);
    } catch (const vk::SystemError& error) {
        rethrow_resource_error(error);
    }

private:
    friend class Commands;
    friend class Queue;
    vk::raii::Context context_;
    vk::raii::Instance instance_ { nullptr };
    vk::raii::PhysicalDevice physical_ { nullptr };
    vk::raii::Device device_ { nullptr };
    std::unique_ptr<VmaAllocator_T, decltype(&vmaDestroyAllocator)> allocator_ { nullptr, vmaDestroyAllocator };
    vk::raii::Queue queue_ { nullptr };
    vk::PhysicalDeviceLimits limits_;
    DeviceInfo info_ {};
    uint32_t family_ = 0;
    size_t storage_limit_ = 0;
    bool memory_budget_ = false;
};

class Commands final : public backend::BackendCommands {
public:
    explicit Commands(Device& device) : context_(device) {
        this->pool_ = this->context_.device_.createCommandPool(vk::CommandPoolCreateInfo({}, this->context_.family_));
        auto commands = this->context_.device_.allocateCommandBuffers(
            vk::CommandBufferAllocateInfo(*this->pool_, vk::CommandBufferLevel::ePrimary, 1)
        );
        this->command_ = std::move(commands.front());
    }
    vk::CommandBuffer handle() const { return *this->command_; }
    void reset() override {
        // This pool owns one recording. The HAL rejects resets while pending.
        this->pool_.reset({});
        this->pipeline_ = nullptr;
    }
    void begin() override { this->command_.begin({}); }
    void copy(const backend::BackendRange& source, const backend::BackendRange& destination) override {
        this->barrier(
            vk::PipelineStageFlagBits::eTransfer, vk::AccessFlagBits::eTransferRead | vk::AccessFlagBits::eTransferWrite
        );
        this->command_.copyBuffer(
            static_cast<Buffer*>(source.buffer)->handle(), static_cast<Buffer*>(destination.buffer)->handle(),
            vk::BufferCopy(source.offset, destination.offset, source.size)
        );
    }
    void fill(const backend::BackendRange& buffer, uint32_t value) override {
        this->barrier(vk::PipelineStageFlagBits::eTransfer, vk::AccessFlagBits::eTransferWrite);
        this->command_.fillBuffer(static_cast<Buffer*>(buffer.buffer)->handle(), buffer.offset, buffer.size, value);
    }
    void bind_pipeline(backend::BackendPipeline& base) override {
        this->pipeline_ = &static_cast<Pipeline&>(base);
        this->command_.bindPipeline(vk::PipelineBindPoint::eCompute, *this->pipeline_->pipeline);
    }
    void bind_descriptor_table(backend::BackendDescriptorTable& base) override {
        const auto& table = static_cast<DescriptorTable&>(base);
        if (*table.set) {
            this->command_.bindDescriptorSets(
                vk::PipelineBindPoint::eCompute, *this->pipeline_->layout, 0, *table.set, nullptr
            );
        }
    }
    void push_constants(std::span<const std::byte> push) override {
        if (!push.empty()) {
            this->command_.pushConstants<std::byte>(
                *this->pipeline_->layout, vk::ShaderStageFlagBits::eCompute, 0, push
            );
        }
    }
    void dispatch(std::array<uint32_t, 3> groups) override {
        this->barrier(
            vk::PipelineStageFlagBits::eComputeShader,
            vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite
        );
        this->command_.dispatch(groups[0], groups[1], groups[2]);
    }
    void end() override {
        const vk::MemoryBarrier host(vk::AccessFlagBits::eTransferWrite, vk::AccessFlagBits::eHostRead);
        this->command_.pipelineBarrier(
            vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eHost, {}, host, nullptr, nullptr
        );
        this->command_.end();
    }

private:
    void barrier(vk::PipelineStageFlags stage, vk::AccessFlags access) {
        // Include reads to cover write-after-read hazards across repeated lists
        // and queue submissions, as well as transfer/compute write visibility.
        const vk::MemoryBarrier dependency(
            vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite | vk::AccessFlagBits::eTransferRead |
                vk::AccessFlagBits::eTransferWrite,
            access
        );
        this->command_.pipelineBarrier(
            vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eTransfer, stage, {}, dependency,
            nullptr, nullptr
        );
    }
    Device& context_;
    vk::raii::CommandPool pool_ { nullptr };
    vk::raii::CommandBuffer command_ { nullptr };
    Pipeline* pipeline_ = nullptr;
};

class Queue final : public backend::BackendQueue {
public:
    explicit Queue(Device& device) : context_(device) {}
    void submit(backend::BackendCommands& commands, backend::BackendFence& fence, uint64_t value) override {
        const auto command = static_cast<Commands&>(commands).handle();
        const auto semaphore = static_cast<Fence&>(fence).handle();
        vk::TimelineSemaphoreSubmitInfo values;
        values.setSignalSemaphoreValues(value);
        vk::SubmitInfo submit;
        submit.setCommandBuffers(command).setSignalSemaphores(semaphore).setPNext(&values);
        this->context_.queue_.submit(submit, nullptr);
    }
    void wait_cpu(backend::BackendFence& fence, uint64_t value) override {
        const auto semaphore = static_cast<Fence&>(fence).handle();
        const vk::SemaphoreWaitInfo info({}, semaphore, value);
        if (this->context_.device_.waitSemaphores(info, std::numeric_limits<uint64_t>::max()) != vk::Result::eSuccess) {
            throw std::runtime_error("Vulkan timeline semaphore CPU wait failed");
        }
    }
    void wait_cpu() override { this->context_.queue_.waitIdle(); }

private:
    Device& context_;
};

std::unique_ptr<backend::BackendCommands> Device::create_commands() try {
    return std::make_unique<Commands>(*this);
} catch (const vk::SystemError& error) {
    rethrow_resource_error(error);
}

std::unique_ptr<backend::BackendQueue> Device::create_queue() { return std::make_unique<Queue>(*this); }

export std::unique_ptr<backend::BackendDevice> create_device(uint32_t index) { return std::make_unique<Device>(index); }

// Native enumeration order; public indices are assigned by DeviceRegistry.
export std::vector<DeviceInfo> enumerate_devices() {
    vk::raii::Context context;
    auto instance = create_instance(context);
    auto adapters = enumerate_adapters(instance);
    return adapters | std::views::transform([](auto& entry) { return std::move(entry.info); }) |
           std::ranges::to<std::vector<DeviceInfo>>();
}

} // namespace splat_transform::gpu::vulkan
