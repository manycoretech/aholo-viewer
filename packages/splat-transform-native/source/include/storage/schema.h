#pragma once
#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <type_traits>
#include <vector>

namespace splat_transform::storage {

inline constexpr size_t SIMD_ALIGNMENT = 64;
inline constexpr size_t PAGE_ALIGNMENT = 4096;

constexpr size_t align_up(size_t value, size_t alignment) noexcept {
    return (value + alignment - 1) & ~(alignment - 1);
}

enum class ElementType : uint8_t {
    Byte,
    Float32
};

constexpr size_t element_byte_size(ElementType type) noexcept {
    return type == ElementType::Float32 ? 4 : 1;
}

enum class ResidencyTier : uint8_t {
    Archive = 0, // First to spill (inactive pipeline slots, finished output blocks)
    Cold = 1,    // Wide auxiliary attributes (higher-order SH)
    Warm = 2,    // Secondary geometry / base color
    Hot = 3      // Primary spatial keys / coordinates / active indices
};

enum class AccessPattern : uint8_t {
    ColumnarSoA,  // Independent scalar columns packed SoA within each page (64B aligned)
    RowMajorTuple // Co-accessed vector/record packed row-major T[page_rows][arity] within each page
};

enum class PinHint : uint8_t {
    Normal = 0,
    Streaming = 1 // Scan-resistant: do not pollute hot Clock history on unpin when under pressure
};

struct FieldDesc {
    std::string name;
    ElementType type = ElementType::Float32;
    uint32_t arity = 1; // 1 for scalar SoA column; >=1 for RowMajorTuple
    ResidencyTier tier = ResidencyTier::Warm;
    AccessPattern pattern = AccessPattern::ColumnarSoA;
    uint32_t partition_group = 0;
    bool has_non_zero_default = false;
    std::array<std::byte, 8> default_bytes {};

    size_t row_bytes() const noexcept { return element_byte_size(this->type) * static_cast<size_t>(this->arity); }

    template<typename T>
        requires (sizeof(T) <= 8 && std::is_trivially_copyable_v<T>)
    FieldDesc& with_default(T value) noexcept {
        this->default_bytes.fill(std::byte { 0 });
        std::memcpy(this->default_bytes.data(), &value, sizeof(T));
        this->has_non_zero_default = false;
        for (size_t i = 0; i < sizeof(T); ++i) {
            if (this->default_bytes[i] != std::byte { 0 }) {
                this->has_non_zero_default = true;
                break;
            }
        }
        return *this;
    }
};

struct TableSchema {
    std::vector<FieldDesc> fields;
    uint32_t preferred_page_rows = 65536; // Must compile to power-of-two
};

struct PartitionFieldBinding {
    uint32_t schema_field_index = 0;
    size_t byte_offset_in_page = 0; // Used when layout == ColumnarSoA
    size_t element_size = 4;
    uint32_t arity = 1;
    bool has_non_zero_default = false;
    std::array<std::byte, 8> default_bytes {};
};

struct PartitionPlan {
    uint32_t partition_index = 0;
    uint32_t partition_group = 0;
    ResidencyTier tier = ResidencyTier::Warm;
    AccessPattern layout = AccessPattern::ColumnarSoA;
    size_t row_stride_bytes = 0; // Sum of field row_bytes in this partition
    size_t page_byte_size = 0;   // 4096-aligned physical frame size for page_rows
    bool has_non_zero_default = false;
    std::vector<PartitionFieldBinding> fields;
    uint32_t page_rows = 65536;

    size_t column_byte_offset(size_t local_field_index, uint32_t capacity_rows) const noexcept {
        if (this->layout == AccessPattern::RowMajorTuple || capacity_rows == this->page_rows) {
            return this->fields[local_field_index].byte_offset_in_page;
        }
        size_t offset = 0;
        for (size_t i = 0; i < local_field_index; ++i) {
            offset = align_up(offset, SIMD_ALIGNMENT);
            const auto& f = this->fields[i];
            offset += f.element_size * static_cast<size_t>(f.arity) * static_cast<size_t>(capacity_rows);
        }
        return align_up(offset, SIMD_ALIGNMENT);
    }

    size_t frame_byte_size(uint32_t capacity_rows) const noexcept {
        if (capacity_rows == this->page_rows) {
            return this->page_byte_size;
        }
        size_t raw_bytes = 0;
        if (this->layout == AccessPattern::RowMajorTuple) {
            raw_bytes = this->row_stride_bytes * static_cast<size_t>(capacity_rows);
        } else {
            for (const auto& f : this->fields) {
                raw_bytes = align_up(raw_bytes, SIMD_ALIGNMENT);
                raw_bytes += f.element_size * static_cast<size_t>(f.arity) * static_cast<size_t>(capacity_rows);
            }
        }
        return align_up(std::max(raw_bytes, PAGE_ALIGNMENT), PAGE_ALIGNMENT);
    }
};

inline uint32_t compact_page_capacity_rows(size_t valid_rows, uint32_t page_rows) noexcept {
    if (valid_rows >= static_cast<size_t>(page_rows)) {
        return page_rows;
    }
    const uint32_t min_cap = std::min<uint32_t>(64u, page_rows);
    const uint32_t needed = static_cast<uint32_t>(std::max<size_t>(valid_rows, static_cast<size_t>(min_cap)));
    return std::clamp<uint32_t>(std::bit_ceil(needed), min_cap, page_rows);
}

struct LayoutPlan {
    uint32_t page_rows = 65536;
    uint32_t page_shift = 16;
    uint32_t page_mask = 65535;
    std::vector<PartitionPlan> partitions;

    static LayoutPlan compile(const TableSchema& schema);
};

} // namespace splat_transform::storage
