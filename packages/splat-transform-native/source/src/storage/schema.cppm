export module splat_transform.storage.schema;

import std;
import splat_transform.utility.core;

namespace splat_transform::storage {

export inline constexpr size_t SIMD_ALIGNMENT = 64;
export inline constexpr size_t PAGE_ALIGNMENT = 4096;

inline constexpr uint32_t DEFAULT_PAGE_ROWS = 65536;
inline constexpr uint32_t MAX_PAGE_ROWS = 1u << 30;
inline constexpr uint64_t MAX_EXTENT_RAW_BYTES =
    static_cast<uint64_t>(std::numeric_limits<uint32_t>::max()) & ~static_cast<uint64_t>(PAGE_ALIGNMENT - 1);

export constexpr size_t align_up(size_t value, size_t alignment) noexcept {
    return (value + alignment - 1) & ~(alignment - 1);
}

export enum class ElementType : uint8_t {
    Byte,
    Float32
};

export constexpr size_t element_byte_size(ElementType type) noexcept {
    return type == ElementType::Float32 ? 4 : 1;
}

export enum class ResidencyTier : uint8_t {
    Archive = 0, // First to spill (inactive pipeline slots, finished output blocks)
    Cold = 1,    // Wide auxiliary attributes (higher-order SH)
    Warm = 2,    // Secondary geometry / base color
    Hot = 3      // Primary spatial keys / coordinates / active indices
};

export enum class AccessPattern : uint8_t {
    ColumnarSoA,  // Independent scalar columns packed SoA within each page (64B aligned)
    RowMajorTuple // Co-accessed vector/record packed row-major T[page_rows][arity] within each page
};

export enum class PinHint : uint8_t {
    Normal = 0,
    Streaming = 1 // Scan-resistant: do not pollute hot Clock history on unpin when under pressure
};

export struct FieldDesc {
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
        requires(sizeof(T) <= 8 && std::is_trivially_copyable_v<T>)
    FieldDesc& with_default(T value) noexcept {
        this->default_bytes.fill(std::byte { 0 });
        std::memcpy(this->default_bytes.data(), &value, sizeof(T));
        this->has_non_zero_default = std::ranges::any_of(
            std::span(this->default_bytes).first(sizeof(T)),
            [](std::byte byte) noexcept { return byte != std::byte { 0 }; }
        );
        return *this;
    }
};

export struct TableSchema {
    std::vector<FieldDesc> fields;
    uint32_t preferred_page_rows = 65536; // Must compile to power-of-two
};

export struct PartitionFieldBinding {
    uint32_t schema_field_index = 0;
    size_t byte_offset_in_page = 0; // Used when layout == ColumnarSoA
    size_t element_size = 4;
    uint32_t arity = 1;
    bool has_non_zero_default = false;
    std::array<std::byte, 8> default_bytes {};
};

export struct PartitionPlan {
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

export constexpr uint32_t compact_page_capacity_rows(size_t valid_rows, uint32_t page_rows) noexcept {
    if (valid_rows >= static_cast<size_t>(page_rows)) {
        return page_rows;
    }
    const uint32_t min_cap = std::min<uint32_t>(64u, page_rows);
    const uint32_t needed = static_cast<uint32_t>(std::max<size_t>(valid_rows, static_cast<size_t>(min_cap)));
    return std::clamp<uint32_t>(std::bit_ceil(needed), min_cap, page_rows);
}

struct PartitionGroupKey {
    uint32_t partition_group = 0;
    ResidencyTier tier = ResidencyTier::Warm;
    AccessPattern pattern = AccessPattern::ColumnarSoA;

    auto operator<=>(const PartitionGroupKey&) const = default;
};

export struct LayoutPlan {
    uint32_t page_rows = 65536;
    uint32_t page_shift = 16;
    uint32_t page_mask = 65535;
    std::vector<PartitionPlan> partitions;

    static LayoutPlan compile(const TableSchema& schema) {
        LayoutPlan plan;
        const uint32_t page_rows =
            schema.preferred_page_rows > 0 ? std::bit_ceil(std::min(schema.preferred_page_rows, MAX_PAGE_ROWS))
                                           : DEFAULT_PAGE_ROWS;

        plan.page_rows = page_rows;
        plan.page_shift = static_cast<uint32_t>(std::countr_zero(page_rows));
        plan.page_mask = page_rows - 1u;

        if (schema.fields.empty()) {
            return plan;
        }

        std::map<PartitionGroupKey, std::vector<uint32_t>> grouped_fields;
        for (const auto [i, field] : std::views::enumerate(schema.fields)) {
            if (field.arity == 0) {
                throw std::invalid_argument("FieldDesc arity must be greater than zero: " + field.name);
            }
            grouped_fields[{ field.partition_group, field.tier, field.pattern }].push_back(static_cast<uint32_t>(i));
        }

        plan.partitions.reserve(grouped_fields.size());
        uint32_t partition_index = 0;
        for (const auto& [key, field_indices] : grouped_fields) {
            PartitionPlan part;
            part.partition_index = partition_index;
            part.partition_group = key.partition_group;
            part.tier = key.tier;
            part.layout = key.pattern;
            part.page_rows = page_rows;
            part.fields.reserve(field_indices.size());

            uint64_t running_offset = 0;
            for (const uint32_t schema_idx : field_indices) {
                const auto& field = schema.fields[schema_idx];
                const size_t elem_size = element_byte_size(field.type);
                const size_t field_row_bytes = field.row_bytes();

                PartitionFieldBinding binding;
                binding.schema_field_index = schema_idx;
                binding.element_size = elem_size;
                binding.arity = field.arity;
                binding.has_non_zero_default = field.has_non_zero_default;
                binding.default_bytes = field.default_bytes;

                if (key.pattern == AccessPattern::RowMajorTuple) {
                    binding.byte_offset_in_page = static_cast<size_t>(running_offset);
                    running_offset += static_cast<uint64_t>(field_row_bytes);
                } else {
                    const uint64_t aligned =
                        (running_offset + static_cast<uint64_t>(SIMD_ALIGNMENT - 1)) &
                        ~static_cast<uint64_t>(SIMD_ALIGNMENT - 1);
                    if (static_cast<uint64_t>(field_row_bytes) >
                        MAX_EXTENT_RAW_BYTES / static_cast<uint64_t>(page_rows)) {
                        throw std::overflow_error("Partition page byte size exceeds 32-bit DiskExtent capacity");
                    }
                    const uint64_t col_bytes =
                        static_cast<uint64_t>(field_row_bytes) * static_cast<uint64_t>(page_rows);
                    if (aligned > MAX_EXTENT_RAW_BYTES || col_bytes > MAX_EXTENT_RAW_BYTES - aligned) {
                        throw std::overflow_error("Partition page byte size exceeds 32-bit DiskExtent capacity");
                    }
                    binding.byte_offset_in_page = static_cast<size_t>(aligned);
                    running_offset = aligned + col_bytes;
                }

                part.row_stride_bytes += field_row_bytes;
                part.has_non_zero_default |= field.has_non_zero_default;
                part.fields.push_back(binding);
            }

            uint64_t raw_page_bytes = running_offset;
            if (key.pattern == AccessPattern::RowMajorTuple) {
                if (static_cast<uint64_t>(part.row_stride_bytes) >
                    MAX_EXTENT_RAW_BYTES / static_cast<uint64_t>(page_rows)) {
                    throw std::overflow_error("Partition page byte size exceeds 32-bit DiskExtent capacity");
                }
                raw_page_bytes = static_cast<uint64_t>(part.row_stride_bytes) * static_cast<uint64_t>(page_rows);
            }
            if (raw_page_bytes > MAX_EXTENT_RAW_BYTES) {
                throw std::overflow_error("Partition page byte size exceeds 32-bit DiskExtent capacity");
            }
            part.page_byte_size =
                align_up(std::max<size_t>(static_cast<size_t>(raw_page_bytes), PAGE_ALIGNMENT), PAGE_ALIGNMENT);
            if (part.page_byte_size > std::numeric_limits<uint32_t>::max()) {
                throw std::overflow_error("Partition page byte size exceeds 32-bit DiskExtent capacity");
            }

            plan.partitions.push_back(std::move(part));
            ++partition_index;
        }

        return plan;
    }
};

} // namespace splat_transform::storage
