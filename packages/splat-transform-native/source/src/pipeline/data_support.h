#pragma once
#include <pipeline/context.h>
#include <utility/string.h>
#include <Eigen/Core>
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>

namespace splat_transform::pipeline {
Eigen::Vector3f read_vector3(const io::Json& value);
ComputeBackend parse_backend_value(const io::Json& value, std::string_view prefix);
ComputeBackend parse_compute_backend(
    const io::Json& config, ComputeBackend default_backend, std::string_view prefix
);
void single_block(splat::Splat& data);
void copy_partition_range(
    const splat::Splat& src, size_t src_offset, splat::Splat& dst, size_t dst_offset, size_t count, uint32_t mask
);

template<typename Enum, size_t Count>
Enum parse_enum(const io::Json& value, const std::array<std::string_view, Count>& names, const char* message) {
    if (value.is_string()) {
        const auto found = std::ranges::find(names, utility::lower(value.get<std::string>()));
        if (found != names.end()) {
            return static_cast<Enum>(found - names.begin());
        }
    } else if (value.is_number_integer()) {
        const auto index = value.get<int64_t>();
        if (index >= 0 && static_cast<size_t>(index) < names.size()) {
            return static_cast<Enum>(index);
        }
    }
    throw std::runtime_error(message);
}
} // namespace splat_transform::pipeline
