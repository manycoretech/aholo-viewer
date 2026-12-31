export module splat_transform.storage.tiered_table;

import std;
import splat_transform.utility.core;
import splat_transform.storage.schema;
import splat_transform.storage.tiered_cache;

namespace splat_transform::storage {

void zero_frame_padding(const PartitionPlan& plan, uint32_t capacity_rows, std::byte* frame) noexcept {
    if (frame == nullptr) {
        return;
    }
    const size_t frame_bytes = plan.frame_byte_size(capacity_rows);
    size_t raw_used_bytes = 0;
    if (plan.layout == AccessPattern::RowMajorTuple) {
        raw_used_bytes = plan.row_stride_bytes * static_cast<size_t>(capacity_rows);
    } else {
        size_t offset = 0;
        for (const auto& binding : plan.fields) {
            const size_t aligned = align_up(offset, SIMD_ALIGNMENT);
            if (aligned > offset) {
                std::memset(frame + offset, 0, aligned - offset);
            }
            offset = aligned +
                     binding.element_size * static_cast<size_t>(binding.arity) * static_cast<size_t>(capacity_rows);
        }
        raw_used_bytes = offset;
    }
    if (frame_bytes > raw_used_bytes) {
        std::memset(frame + raw_used_bytes, 0, frame_bytes - raw_used_bytes);
    }
}

void copy_prototype_tail_rows(
    const PartitionPlan& plan,
    uint32_t capacity_rows,
    const std::byte* prototype_frame,
    std::byte* target_frame,
    size_t start_row,
    size_t end_row
) noexcept {
    if (prototype_frame == nullptr || target_frame == nullptr || start_row >= end_row) {
        return;
    }
    const size_t row_count = end_row - start_row;
    if (plan.layout == AccessPattern::RowMajorTuple) {
        const size_t offset = start_row * plan.row_stride_bytes;
        std::memcpy(target_frame + offset, prototype_frame + offset, row_count * plan.row_stride_bytes);
    } else {
        for (size_t f = 0; f < plan.fields.size(); ++f) {
            const auto& binding = plan.fields[f];
            const size_t field_row_bytes = binding.element_size * static_cast<size_t>(binding.arity);
            const size_t col_offset = plan.column_byte_offset(f, capacity_rows);
            const size_t offset = col_offset + start_row * field_row_bytes;
            std::memcpy(target_frame + offset, prototype_frame + offset, row_count * field_row_bytes);
        }
    }
}

void copy_page_prefix_rows(
    const PartitionPlan& plan,
    uint32_t src_capacity_rows,
    const std::byte* src_frame,
    uint32_t dst_capacity_rows,
    std::byte* dst_frame,
    size_t row_count
) noexcept {
    if (src_frame == nullptr || dst_frame == nullptr || row_count == 0) {
        return;
    }
    if (plan.layout == AccessPattern::RowMajorTuple) {
        std::memcpy(dst_frame, src_frame, row_count * plan.row_stride_bytes);
    } else {
        for (size_t f = 0; f < plan.fields.size(); ++f) {
            const auto& binding = plan.fields[f];
            const size_t field_row_bytes = binding.element_size * static_cast<size_t>(binding.arity);
            const size_t src_col_offset = plan.column_byte_offset(f, src_capacity_rows);
            const size_t dst_col_offset = plan.column_byte_offset(f, dst_capacity_rows);
            std::memcpy(dst_frame + dst_col_offset, src_frame + src_col_offset, row_count * field_row_bytes);
        }
    }
}

export template<bool Writable>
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

export using PartitionReadLease = PartitionLease<false>;
export using PartitionWriteLease = PartitionLease<true>;

export class TieredTable {
public:
    TieredTable() = default;

    TieredTable(const TableSchema& schema, size_t row_count, std::shared_ptr<TieredCache> cache = nullptr)
        : cache_(cache ? std::move(cache) : TieredCache::current()),
          layout_(std::make_shared<LayoutPlan>(LayoutPlan::compile(schema))),
          row_count_(row_count),
          page_count_(
              row_count == 0 ? 0
                             : (row_count + static_cast<size_t>(this->layout_->page_rows) - 1) /
                                   static_cast<size_t>(this->layout_->page_rows)
          ) {
        this->partitions_.resize(this->layout_->partitions.size());
        for (size_t p = 0; p < this->layout_->partitions.size(); ++p) {
            const auto& plan = this->layout_->partitions[p];
            auto& storage = this->partitions_[p];
            storage.pages.reserve(this->page_count_);
            for (size_t page = 0; page < this->page_count_; ++page) {
                const size_t valid_rows = this->page_valid_rows(page);
                const uint32_t cap_rows = compact_page_capacity_rows(valid_rows, plan.page_rows);
                auto proto = this->prototype_for_capacity(plan, storage, cap_rows);
                storage.pages.emplace_back(
                    this->cache_->create_page(plan.frame_byte_size(cap_rows), cap_rows, plan.tier, std::move(proto))
                );
            }
        }
    }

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

    size_t page_valid_rows(size_t page_index) const noexcept {
        if (page_index >= this->page_count_ || !this->layout_) {
            return 0;
        }
        const size_t start = page_index * static_cast<size_t>(this->layout_->page_rows);
        return std::min<size_t>(static_cast<size_t>(this->layout_->page_rows), this->row_count_ - start);
    }

    uint32_t page_capacity_rows(size_t partition_index, size_t page_index) const noexcept {
        if (partition_index >= this->partitions_.size() ||
            page_index >= this->partitions_[partition_index].pages.size()) {
            return 0;
        }
        const auto& page = this->partitions_[partition_index].pages[page_index];
        return page ? TieredCache::page_capacity_rows(*page) : 0;
    }

    size_t partition_count() const noexcept { return this->partitions_.size(); }

    const LayoutPlan& layout() const noexcept {
        static const LayoutPlan empty_layout {};
        return this->layout_ ? *this->layout_ : empty_layout;
    }
    const std::shared_ptr<TieredCache>& cache() const noexcept { return this->cache_; }

    void resize(size_t new_row_count) {
        if (new_row_count == this->row_count_) {
            return;
        }
        if (!this->cache_ || !this->layout_) {
            if (new_row_count == 0) {
                return;
            }
            throw std::logic_error("Cannot resize a default-constructed TieredTable without schema");
        }

        const size_t old_row_count = this->row_count_;
        const size_t old_page_count = this->page_count_;
        const size_t page_rows = static_cast<size_t>(this->layout_->page_rows);
        const size_t new_page_count = new_row_count == 0 ? 0 : (new_row_count + page_rows - 1) / page_rows;

        // Grow or reset newly exposed tail rows on a previously partial last page.
        if (old_row_count > 0 && new_row_count > old_row_count) {
            const size_t tail_page = (old_row_count - 1) >> this->layout_->page_shift;
            const size_t old_valid = old_row_count - (tail_page << this->layout_->page_shift);
            if (old_valid < page_rows) {
                const size_t new_valid =
                    std::min<size_t>(page_rows, new_row_count - (tail_page << this->layout_->page_shift));
                for (size_t p = 0; p < this->partitions_.size(); ++p) {
                    const auto& plan = this->layout_->partitions[p];
                    auto& part = this->partitions_[p];
                    auto& page = part.pages[tail_page];
                    const ResidencyTier eff_tier = this->tier_override_.value_or(plan.tier);
                    const uint32_t old_cap = TieredCache::page_capacity_rows(*page);
                    const bool is_prototype = TieredCache::page_is_prototype(*page);

                    if (new_valid > static_cast<size_t>(old_cap)) {
                        const uint32_t new_cap = compact_page_capacity_rows(new_valid, plan.page_rows);
                        auto new_proto = this->prototype_for_capacity(plan, part, new_cap);
                        auto new_page = TablePageRef(
                            this->cache_->create_page(plan.frame_byte_size(new_cap), new_cap, eff_tier, new_proto)
                        );
                        if (!is_prototype) {
                            const std::byte* src_data = this->cache_->pin_read(*page, eff_tier, PinHint::Normal);
                            PartitionReadLease src_lease(
                                this->cache_, page.block, &plan, src_data, old_valid, old_cap, PinHint::Normal
                            );
                            if (src_data != TieredCache::page_prototype_data(*page)) {
                                std::byte* dst_data =
                                    this->cache_->pin_write(*new_page, eff_tier, true, PinHint::Normal);
                                PartitionWriteLease dst_lease(
                                    this->cache_, new_page.block, &plan, dst_data, new_valid, new_cap, PinHint::Normal
                                );
                                copy_page_prefix_rows(plan, old_cap, src_data, new_cap, dst_data, old_valid);
                                copy_prototype_tail_rows(
                                    plan, new_cap, new_proto.get(), dst_data, old_valid, static_cast<size_t>(new_cap)
                                );
                                zero_frame_padding(plan, new_cap, dst_data);
                            }
                        }
                        page = std::move(new_page);
                    } else if (!is_prototype) {
                        if (page.is_shared()) {
                            page = TablePageRef(this->cache_->clone_page_cow_target(*page, eff_tier));
                        }
                        std::byte* writable = this->cache_->pin_write(*page, eff_tier, false, PinHint::Normal);
                        PartitionWriteLease dst_lease(
                            this->cache_, page.block, &plan, writable, new_valid, old_cap, PinHint::Normal
                        );
                        copy_prototype_tail_rows(
                            plan, old_cap, TieredCache::page_prototype_data(*page), writable, old_valid, new_valid
                        );
                    }
                }
            }
        }

        for (size_t p = 0; p < this->partitions_.size(); ++p) {
            const auto& plan = this->layout_->partitions[p];
            auto& part = this->partitions_[p];
            if (new_page_count < old_page_count) {
                part.pages.resize(new_page_count);
            } else if (new_page_count > old_page_count) {
                const ResidencyTier eff_tier = this->tier_override_.value_or(plan.tier);
                part.pages.reserve(new_page_count);
                for (size_t page = old_page_count; page < new_page_count; ++page) {
                    const size_t start = page * page_rows;
                    const size_t valid_rows = std::min<size_t>(page_rows, new_row_count - start);
                    const uint32_t cap_rows = compact_page_capacity_rows(valid_rows, plan.page_rows);
                    auto proto = this->prototype_for_capacity(plan, part, cap_rows);
                    part.pages.emplace_back(
                        this->cache_->create_page(plan.frame_byte_size(cap_rows), cap_rows, eff_tier, std::move(proto))
                    );
                }
            }
        }

        this->row_count_ = new_row_count;
        this->page_count_ = new_page_count;
    }

    void clear() {
        this->row_count_ = 0;
        this->page_count_ = 0;
        for (auto& part : this->partitions_) {
            part.pages.clear();
        }
    }

    // Pins one partition's page. pin_write performs COW split automatically when shared across live tables.
    PartitionReadLease pin_read_partition(
        size_t partition_index,
        size_t page_index,
        PinHint hint = PinHint::Normal
    ) const {
        if (partition_index >= this->partitions_.size() || page_index >= this->page_count_) {
            throw std::out_of_range("TieredTable::pin_read_partition index out of range");
        }
        const auto& plan = this->layout_->partitions[partition_index];
        const auto& page = this->partitions_[partition_index].pages[page_index];
        const ResidencyTier eff_tier = this->tier_override_.value_or(plan.tier);
        const std::byte* data = this->cache_->pin_read(*page, eff_tier, hint);
        return PartitionReadLease(
            this->cache_, page.block, &plan, data, this->page_valid_rows(page_index),
            TieredCache::page_capacity_rows(*page), hint
        );
    }

    PartitionWriteLease pin_write_partition(
        size_t partition_index,
        size_t page_index,
        bool overwrite_full_page = false,
        PinHint hint = PinHint::Normal
    ) {
        if (partition_index >= this->partitions_.size() || page_index >= this->page_count_) {
            throw std::out_of_range("TieredTable::pin_write_partition index out of range");
        }
        const auto& plan = this->layout_->partitions[partition_index];
        auto& page = this->partitions_[partition_index].pages[page_index];
        const ResidencyTier eff_tier = this->tier_override_.value_or(plan.tier);

        if (page.is_shared()) {
            if (overwrite_full_page) {
                page = TablePageRef(this->cache_->create_page(
                    TieredCache::page_byte_size(*page),
                    TieredCache::page_capacity_rows(*page),
                    eff_tier,
                    TieredCache::page_prototype_frame(*page)
                ));
            } else {
                page = TablePageRef(this->cache_->clone_page_cow_target(*page, eff_tier));
            }
        }

        std::byte* data = this->cache_->pin_write(*page, eff_tier, overwrite_full_page, hint);
        const size_t valid_rows = this->page_valid_rows(page_index);
        const uint32_t cap_rows = TieredCache::page_capacity_rows(*page);
        if (overwrite_full_page) {
            if (valid_rows < static_cast<size_t>(cap_rows)) {
                copy_prototype_tail_rows(
                    plan, cap_rows, TieredCache::page_prototype_data(*page), data, valid_rows,
                    static_cast<size_t>(cap_rows)
                );
            }
            zero_frame_padding(plan, cap_rows, data);
        }
        return PartitionWriteLease(this->cache_, page.block, &plan, data, valid_rows, cap_rows, hint);
    }

    // Drops or replaces a single partition without touching other partitions (e.g., O(1) SH truncation).
    void drop_tail_partitions(size_t keep_partition_count) {
        if (keep_partition_count >= this->partitions_.size()) {
            return;
        }
        this->partitions_.resize(keep_partition_count);
        auto next_layout = std::make_shared<LayoutPlan>(*this->layout_);
        next_layout->partitions.resize(keep_partition_count);
        this->layout_ = std::move(next_layout);
    }

    void reset_partition_pages(size_t partition_index, size_t page_begin, size_t page_end) {
        if (partition_index >= this->partitions_.size() || !this->cache_ || !this->layout_) {
            return;
        }
        auto& storage = this->partitions_[partition_index];
        const size_t clamped_end = std::min(page_end, storage.pages.size());
        if (page_begin >= clamped_end) {
            return;
        }
        const auto& plan = this->layout_->partitions[partition_index];
        const ResidencyTier eff_tier = this->tier_override_.value_or(plan.tier);
        for (size_t page = page_begin; page < clamped_end; ++page) {
            auto& ref = storage.pages[page];
            if (ref && TieredCache::page_is_prototype(*ref) && !ref.is_shared()) {
                continue;
            }
            const size_t valid_rows = this->page_valid_rows(page);
            const uint32_t cap_rows = compact_page_capacity_rows(valid_rows, plan.page_rows);
            auto proto = this->prototype_for_capacity(plan, storage, cap_rows);
            ref = TablePageRef(
                this->cache_->create_page(plan.frame_byte_size(cap_rows), cap_rows, eff_tier, std::move(proto))
            );
        }
    }

    std::shared_ptr<PageControlBlock> share_page_block(size_t partition_index, size_t page_index) const noexcept {
        if (partition_index >= this->partitions_.size() ||
            page_index >= this->partitions_[partition_index].pages.size()) {
            return {};
        }
        return this->partitions_[partition_index].pages[page_index].block;
    }

    void set_shared_page_block(
        size_t partition_index,
        size_t page_index,
        std::shared_ptr<PageControlBlock> block
    ) {
        if (partition_index >= this->partitions_.size() ||
            page_index >= this->partitions_[partition_index].pages.size()) {
            throw std::out_of_range("TieredTable::set_shared_page_block index out of range");
        }
        if (!block) {
            throw std::invalid_argument("TieredTable::set_shared_page_block requires a non-null PageControlBlock");
        }
        const uint32_t block_cap = TieredCache::page_capacity_rows(*block);
        if (static_cast<size_t>(block_cap) < this->page_valid_rows(page_index)) {
            throw std::invalid_argument(
                "TieredTable::set_shared_page_block block capacity is smaller than valid rows"
            );
        }
        const auto& plan = this->layout_->partitions[partition_index];
        if (TieredCache::page_byte_size(*block) != plan.frame_byte_size(block_cap)) {
            throw std::invalid_argument(
                "TieredTable::set_shared_page_block block byte size does not match partition layout"
            );
        }
        this->partitions_[partition_index].pages[page_index] = TablePageRef(std::move(block));
    }

    // Lifecycle residency hints
    void set_tier_override(std::optional<ResidencyTier> tier_override) {
        this->tier_override_ = tier_override;
        if (!this->cache_ || !this->layout_) {
            return;
        }
        for (size_t p = 0; p < this->partitions_.size(); ++p) {
            const ResidencyTier eff_tier = tier_override.value_or(this->layout_->partitions[p].tier);
            for (const auto& page : this->partitions_[p].pages) {
                if (!page) {
                    continue;
                }
                // Do not demote COW-shared pages to Archive while another live table still shares them.
                if (eff_tier == ResidencyTier::Archive && page.is_shared()) {
                    continue;
                }
                this->cache_->update_page_tier(*page, eff_tier);
            }
        }
    }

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
    ) {
        if (capacity_rows == plan.page_rows) {
            if (!storage.full_prototype_frame) {
                storage.full_prototype_frame = this->cache_->build_prototype_frame(plan, plan.page_rows);
            }
            return storage.full_prototype_frame;
        }
        return this->cache_->build_prototype_frame(plan, capacity_rows);
    }

    std::shared_ptr<TieredCache> cache_;
    std::shared_ptr<const LayoutPlan> layout_;
    size_t row_count_ = 0;
    size_t page_count_ = 0;
    std::optional<ResidencyTier> tier_override_;
    std::vector<PartitionStorage> partitions_;
};

// Convenience 1-partition typed out-of-core array backed by TieredTable.
export template<typename T>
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

    template<typename Self>
    auto&& table(this Self&& self) noexcept {
        return std::forward_like<Self>(self.table_);
    }

private:
    TieredTable table_;
};

} // namespace splat_transform::storage
