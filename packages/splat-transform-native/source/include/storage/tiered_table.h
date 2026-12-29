#pragma once
#include <storage/schema.h>
#include <storage/tiered_cache.h>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

namespace splat_transform::storage {

template<bool Writable>
class PartitionLease {
public:
    using BytePtr = std::conditional_t<Writable, std::byte*, const std::byte*>;

    PartitionLease() noexcept = default;
    PartitionLease(
        std::shared_ptr<TieredCache> cache,
        std::shared_ptr<PageControlBlock> page,
        const PartitionPlan* plan,
        BytePtr data,
        size_t valid_rows,
        uint32_t capacity_rows,
        PinHint hint
    ) noexcept
        : cache_(std::move(cache)),
          page_(std::move(page)),
          plan_(plan),
          data_(data),
          valid_rows_(valid_rows),
          capacity_rows_(capacity_rows),
          hint_(hint) {}

    PartitionLease(const PartitionLease&) = delete;
    PartitionLease& operator=(const PartitionLease&) = delete;

    PartitionLease(PartitionLease&& other) noexcept
        : cache_(std::move(other.cache_)),
          page_(std::move(other.page_)),
          plan_(std::exchange(other.plan_, nullptr)),
          data_(std::exchange(other.data_, nullptr)),
          valid_rows_(std::exchange(other.valid_rows_, 0)),
          capacity_rows_(std::exchange(other.capacity_rows_, 0)),
          hint_(other.hint_) {}

    PartitionLease& operator=(PartitionLease&& other) noexcept {
        if (this != &other) {
            this->reset();
            this->cache_ = std::move(other.cache_);
            this->page_ = std::move(other.page_);
            this->plan_ = std::exchange(other.plan_, nullptr);
            this->data_ = std::exchange(other.data_, nullptr);
            this->valid_rows_ = std::exchange(other.valid_rows_, 0);
            this->capacity_rows_ = std::exchange(other.capacity_rows_, 0);
            this->hint_ = other.hint_;
        }
        return *this;
    }

    ~PartitionLease() noexcept { this->reset(); }

    void reset() noexcept {
        if (this->cache_ && this->page_ && this->data_ != nullptr) {
            this->cache_->unpin(*this->page_, Writable, this->hint_);
        }
        this->data_ = nullptr;
        this->valid_rows_ = 0;
        this->capacity_rows_ = 0;
        this->plan_ = nullptr;
        this->page_.reset();
        this->cache_.reset();
    }

    explicit operator bool() const noexcept { return this->data_ != nullptr; }
    size_t rows() const noexcept { return this->valid_rows_; }

    template<typename T>
        requires std::is_trivially_copyable_v<T>
    std::span<std::conditional_t<Writable, T, const T>> column(size_t local_field_index) const noexcept {
        using Elem = std::conditional_t<Writable, T, const T>;
        const auto& binding = this->plan_->fields[local_field_index];
        const size_t offset = this->plan_->column_byte_offset(local_field_index, this->capacity_rows_);
        auto* ptr = reinterpret_cast<Elem*>(this->data_ + offset);
        return { ptr, this->valid_rows_ * binding.arity };
    }

    template<typename T>
        requires std::is_trivially_copyable_v<T>
    std::span<std::conditional_t<Writable, T, const T>> tuples() const noexcept {
        using Elem = std::conditional_t<Writable, T, const T>;
        const size_t elems_per_row = this->plan_->row_stride_bytes / sizeof(T);
        return { reinterpret_cast<Elem*>(this->data_), this->valid_rows_ * elems_per_row };
    }

private:
    std::shared_ptr<TieredCache> cache_;
    std::shared_ptr<PageControlBlock> page_;
    const PartitionPlan* plan_ = nullptr;
    BytePtr data_ = nullptr;
    size_t valid_rows_ = 0;
    uint32_t capacity_rows_ = 0;
    PinHint hint_ = PinHint::Normal;
};

using PartitionReadLease = PartitionLease<false>;
using PartitionWriteLease = PartitionLease<true>;

class TieredTable {
public:
    TieredTable() = default;
    TieredTable(const TableSchema& schema, size_t row_count, std::shared_ptr<TieredCache> cache = nullptr);

    // Copy performs O(num_pages) Copy-on-Write page sharing (zero frame/disk copy).
    TieredTable(const TieredTable& other) = default;
    TieredTable& operator=(const TieredTable& other) = default;
    TieredTable(TieredTable&& other) noexcept = default;
    TieredTable& operator=(TieredTable&& other) noexcept = default;

    size_t row_count() const noexcept { return this->row_count_; }
    bool empty() const noexcept { return this->row_count_ == 0; }
    size_t page_rows() const noexcept { return this->layout().page_rows; }
    uint32_t page_shift() const noexcept { return this->layout().page_shift; }
    uint32_t page_mask() const noexcept { return this->layout().page_mask; }
    size_t page_count() const noexcept { return this->page_count_; }
    size_t page_valid_rows(size_t page_index) const noexcept;
    uint32_t page_capacity_rows(size_t partition_index, size_t page_index) const noexcept;
    size_t partition_count() const noexcept { return this->partitions_.size(); }

    const LayoutPlan& layout() const noexcept {
        static const LayoutPlan empty_layout {};
        return this->layout_ ? *this->layout_ : empty_layout;
    }
    const std::shared_ptr<TieredCache>& cache() const noexcept { return this->cache_; }

    void resize(size_t new_row_count);
    void clear();

    // Pins one partition's page. pin_write performs COW split automatically when shared across live tables.
    PartitionReadLease pin_read_partition(
        size_t partition_index,
        size_t page_index,
        PinHint hint = PinHint::Normal
    ) const;
    PartitionWriteLease pin_write_partition(
        size_t partition_index,
        size_t page_index,
        bool overwrite_full_page = false,
        PinHint hint = PinHint::Normal
    );

    // Drops or replaces a single partition without touching other partitions (e.g., O(1) SH truncation).
    void drop_tail_partitions(size_t keep_partition_count);
    void reset_partition_pages(size_t partition_index, size_t page_begin, size_t page_end);
    std::shared_ptr<PageControlBlock> share_page_block(size_t partition_index, size_t page_index) const noexcept;
    void set_shared_page_block(size_t partition_index, size_t page_index, std::shared_ptr<PageControlBlock> block);

    // Lifecycle residency hints
    void set_tier_override(std::optional<ResidencyTier> tier_override);

private:
    struct TablePageRef {
        std::shared_ptr<PageControlBlock> block;

        TablePageRef() noexcept = default;
        explicit TablePageRef(std::shared_ptr<PageControlBlock> page) noexcept : block(std::move(page)) {
            if (this->block) {
                TieredCache::page_add_table_ref(*this->block);
            }
        }
        TablePageRef(const TablePageRef& other) noexcept : block(other.block) {
            if (this->block) {
                TieredCache::page_add_table_ref(*this->block);
            }
        }
        TablePageRef(TablePageRef&& other) noexcept = default;
        TablePageRef& operator=(const TablePageRef& other) noexcept {
            if (this->block != other.block) {
                this->reset();
                this->block = other.block;
                if (this->block) {
                    TieredCache::page_add_table_ref(*this->block);
                }
            }
            return *this;
        }
        TablePageRef& operator=(TablePageRef&& other) noexcept {
            if (this != &other) {
                this->reset();
                this->block = std::move(other.block);
            }
            return *this;
        }
        ~TablePageRef() noexcept { this->reset(); }

        void reset() noexcept {
            if (this->block) {
                TieredCache::page_release_table_ref(*this->block);
                this->block.reset();
            }
        }

        explicit operator bool() const noexcept { return static_cast<bool>(this->block); }
        PageControlBlock* get() const noexcept { return this->block.get(); }
        PageControlBlock& operator*() const noexcept { return *this->block; }
        bool is_shared() const noexcept {
            return this->block && TieredCache::page_table_ref_count(*this->block) > 1;
        }
    };

    struct PartitionStorage {
        std::shared_ptr<const std::byte[]> full_prototype_frame;
        std::vector<TablePageRef> pages;
    };

    std::shared_ptr<const std::byte[]> prototype_for_capacity(
        const PartitionPlan& plan,
        PartitionStorage& storage,
        uint32_t capacity_rows
    );

    std::shared_ptr<TieredCache> cache_;
    std::shared_ptr<const LayoutPlan> layout_;
    size_t row_count_ = 0;
    size_t page_count_ = 0;
    std::optional<ResidencyTier> tier_override_;
    std::vector<PartitionStorage> partitions_;
};

// Convenience 1-partition typed out-of-core array backed by TieredTable.
template<typename T>
    requires(std::is_trivially_copyable_v<T> && alignof(T) <= SIMD_ALIGNMENT)
class TieredArray {
public:
    TieredArray() = default;
    explicit TieredArray(
        size_t count,
        ResidencyTier tier = ResidencyTier::Warm,
        std::shared_ptr<TieredCache> cache = nullptr,
        uint32_t page_rows = 262144
    ) {
        FieldDesc field {
            .name = "value",
            .type = ElementType::Byte,
            .arity = static_cast<uint32_t>(sizeof(T)),
            .tier = tier,
            .pattern = AccessPattern::RowMajorTuple,
            .partition_group = 0
        };
        this->table_ = TieredTable(TableSchema { { std::move(field) }, page_rows }, count, std::move(cache));
    }

    size_t size() const noexcept { return this->table_.row_count(); }
    bool empty() const noexcept { return this->table_.empty(); }
    size_t page_rows() const noexcept { return this->table_.page_rows(); }
    size_t page_count() const noexcept { return this->table_.page_count(); }

    PartitionReadLease pin_read_page(size_t page_index, PinHint hint = PinHint::Normal) const {
        return this->table_.pin_read_partition(0, page_index, hint);
    }
    PartitionWriteLease pin_write_page(size_t page_index, bool overwrite_all = false, PinHint hint = PinHint::Normal) {
        return this->table_.pin_write_partition(0, page_index, overwrite_all, hint);
    }

    TieredTable& table() noexcept { return this->table_; }
    const TieredTable& table() const noexcept { return this->table_; }

private:
    TieredTable table_;
};

} // namespace splat_transform::storage
