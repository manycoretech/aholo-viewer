#pragma once
#include <splat/splat.h>
#include <storage/schema.h>
#include <cstddef>
#include <span>

namespace splat_transform::splat {
// Borrow one scalar attribute without creating a column-oriented copy of a cloud.
class AttributeView {
public:
    explicit AttributeView(std::span<const float> values, size_t stride = 1)
        : values_(values), size_(values.empty() ? 0 : 1 + (values.size() - 1) / stride), stride_(stride) {}
    AttributeView(const Splat& splat, size_t attribute)
        : splat_(&splat), attribute_(attribute) {}
    AttributeView(Splat&&, size_t) = delete;

    size_t size() const noexcept { return this->splat_ != nullptr ? this->splat_->size() : this->size_; }

    float operator[](size_t index) const {
        if (this->splat_ != nullptr) {
            return this->splat_->attribute(index, this->attribute_);
        }
        return this->values_[index * this->stride_];
    }

    void copy_range(
        size_t start_row,
        size_t count,
        std::span<float> out,
        storage::PinHint hint = storage::PinHint::Normal
    ) const;

private:
    std::span<const float> values_;
    const Splat* splat_ = nullptr;
    size_t size_ = 0;
    size_t attribute_ = 0;
    size_t stride_ = 1;
};
} // namespace splat_transform::splat
