#include <gpu/context.h>
#include "backend.h"
#include <utility/logger.h>
#include <stdexcept>
#include <string>
#include <utility>

namespace splat_transform::gpu {
namespace detail {
void DeviceRegistry::append(std::vector<DeviceInfo> devices, Factory factory) {
    uint32_t backend_index = 0;
    for (auto& info : devices) {
        info.index = static_cast<uint32_t>(this->entries_.size());
        this->entries_.push_back({ std::move(info), backend_index++, factory });
    }
}
void DeviceRegistry::append_backend(std::string_view name, Enumerator enumerate, Factory factory) {
    try {
        this->append(enumerate(), factory);
    } catch (const std::exception& error) {
        this->errors_.push_back(std::string(name) + ": " + error.what());
    } catch (...) {
        this->errors_.push_back(std::string(name) + ": unknown enumeration error");
    }
}
std::vector<DeviceInfo> DeviceRegistry::devices() const {
    std::vector<DeviceInfo> result;
    result.reserve(this->entries_.size());
    for (const auto& entry : this->entries_) {
        result.push_back(entry.info);
    }
    return result;
}
std::pair<DeviceInfo, std::unique_ptr<BackendDevice>> DeviceRegistry::create_with_info(uint32_t index) const {
    if (this->entries_.empty()) {
        std::string message = "No compatible GPU device is available";
        if (!this->errors_.empty()) {
            message += " (";
            for (size_t i = 0; i < this->errors_.size(); ++i) {
                if (i) {
                    message += "; ";
                }
                message += this->errors_[i];
            }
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
std::unique_ptr<BackendDevice> DeviceRegistry::create(uint32_t index) const {
    return this->create_with_info(index).second;
}
namespace {
uint32_t selected_device = 0;
std::unique_ptr<DeviceState> device_context;
DeviceRegistry enumerate_registry() {
    DeviceRegistry registry;
#ifdef SPLAT_TRANSFORM_BACKEND_D3D12
    registry.append_backend("D3D12", enumerate_d3d12_devices, create_d3d12_device);
#endif
#ifdef SPLAT_TRANSFORM_BACKEND_VULKAN
    registry.append_backend("Vulkan", enumerate_vulkan_devices, create_vulkan_device);
#endif
    return registry;
}
} // namespace
DeviceState& context() {
    if (!device_context) {
        auto [info, backend] = enumerate_registry().create_with_info(selected_device);
        device_context = std::make_unique<DeviceState>(std::move(info), std::move(backend));
    }
    return *device_context;
}
} // namespace detail
std::vector<DeviceInfo> enumerate_devices() { return detail::enumerate_registry().devices(); }
void select_device(uint32_t index) {
    if (index != detail::selected_device) {
        detail::device_context.reset();
    }
    detail::selected_device = index;
}
DeviceGuard::~DeviceGuard() { detail::device_context.reset(); }
} // namespace splat_transform::gpu
