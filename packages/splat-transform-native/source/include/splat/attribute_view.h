#pragma once
#include <splat/splat.h>
#include <cstddef>
#include <span>

namespace splat_transform::splat {
// Borrow one scalar attribute without creating a column-oriented copy of a cloud.
class AttributeView {
public:
    explicit AttributeView(std::span<const float> values, size_t stride = 1)
        : values_(values), size_(values.empty() ? 0 : 1 + (values.size() - 1) / stride), stride_(stride) {}
    AttributeView(const Splat& splat, size_t attribute)
        : gaussians_(splat.gaussians), size_(splat.size()), attribute_(attribute) {}
    AttributeView(Splat&&, size_t) = delete;
    size_t size() const noexcept { return this->size_; }
    const float& operator[](size_t index) const {
        return this->gaussians_.empty() ? this->values_[index * this->stride_]
                                        : this->gaussians_[index].attribute(this->attribute_);
    }

private:
    std::span<const float> values_;
    std::span<const Gaussian> gaussians_;
    size_t size_;
    size_t attribute_ = 0;
    size_t stride_ = 1;
};
} // namespace splat_transform::splat
