#include <storage/schema.h>
#include <algorithm>
#include <bit>
#include <compare>
#include <limits>
#include <map>
#include <stdexcept>

namespace splat_transform::storage {
namespace {

constexpr uint32_t DEFAULT_PAGE_ROWS = 65536;
constexpr uint32_t MAX_PAGE_ROWS = 1u << 30;
constexpr uint64_t MAX_EXTENT_RAW_BYTES =
    static_cast<uint64_t>(std::numeric_limits<uint32_t>::max()) & ~static_cast<uint64_t>(PAGE_ALIGNMENT - 1);

struct PartitionGroupKey {
    uint32_t partition_group = 0;
    ResidencyTier tier = ResidencyTier::Warm;
    AccessPattern pattern = AccessPattern::ColumnarSoA;

    auto operator<=>(const PartitionGroupKey&) const = default;
};

} // namespace

LayoutPlan LayoutPlan::compile(const TableSchema& schema) {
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
    for (size_t i = 0; i < schema.fields.size(); ++i) {
        const auto& field = schema.fields[i];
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
                    (running_offset + static_cast<uint64_t>(SIMD_ALIGNMENT - 1)) & ~static_cast<uint64_t>(SIMD_ALIGNMENT - 1);
                if (static_cast<uint64_t>(field_row_bytes) > MAX_EXTENT_RAW_BYTES / static_cast<uint64_t>(page_rows)) {
                    throw std::overflow_error("Partition page byte size exceeds 32-bit DiskExtent capacity");
                }
                const uint64_t col_bytes = static_cast<uint64_t>(field_row_bytes) * static_cast<uint64_t>(page_rows);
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
            if (static_cast<uint64_t>(part.row_stride_bytes) > MAX_EXTENT_RAW_BYTES / static_cast<uint64_t>(page_rows)) {
                throw std::overflow_error("Partition page byte size exceeds 32-bit DiskExtent capacity");
            }
            raw_page_bytes = static_cast<uint64_t>(part.row_stride_bytes) * static_cast<uint64_t>(page_rows);
        }
        if (raw_page_bytes > MAX_EXTENT_RAW_BYTES) {
            throw std::overflow_error("Partition page byte size exceeds 32-bit DiskExtent capacity");
        }
        part.page_byte_size = align_up(std::max<size_t>(static_cast<size_t>(raw_page_bytes), PAGE_ALIGNMENT), PAGE_ALIGNMENT);
        if (part.page_byte_size > std::numeric_limits<uint32_t>::max()) {
            throw std::overflow_error("Partition page byte size exceeds 32-bit DiskExtent capacity");
        }

        plan.partitions.push_back(std::move(part));
        ++partition_index;
    }

    return plan;
}

} // namespace splat_transform::storage
