#pragma once
#include <storage/tiered_table.h>
#include <Eigen/Core>
#include <Eigen/Geometry>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <numbers>
#include <optional>
#include <span>
#include <type_traits>
#include <variant>
#include <vector>

namespace splat_transform::splat {
inline constexpr float SH_C0 = 0.28209479177387814f;
inline constexpr std::array<size_t, 5> SH_COUNTS { 0, 9, 24, 45, 72 };
inline constexpr uint32_t MAX_SH_DEGREE = SH_COUNTS.size() - 1;

enum Attribute : size_t {
    X,
    Y,
    Z,
    ScaleX,
    ScaleY,
    ScaleZ,
    QuatX,
    QuatY,
    QuatZ,
    QuatW,
    Red,
    Green,
    Blue,
    Alpha,
    ShOffset
};

enum ColumnMask : uint32_t {
    ColNone = 0,
    ColHot = 1u << 0,       // Partition 0: X, Y, Z, Alpha (SoA)
    ColShape = 1u << 1,     // Partition 1: ScaleX..Z, QuatX..W (SoA, QuatW default = 1.0f)
    ColColor = 1u << 2,     // Partition 2: Red, Green, Blue (SoA, DC sh[0..2])
    ColSH = 1u << 3,        // Partition 3: Higher-order SH sh[3..3+sh_count) (RowMajorTuple float[sh_count])
    ColGeometry = ColHot | ColShape,
    ColBase = ColGeometry | ColColor,
    ColAll = ColBase | ColSH
};

class ShCoefficients {
public:
    ShCoefficients() noexcept;
    explicit ShCoefficients(size_t size);
    ShCoefficients(const ShCoefficients& other);
    ShCoefficients(ShCoefficients&& other) noexcept;

    ShCoefficients& operator=(const ShCoefficients& other);
    ShCoefficients& operator=(ShCoefficients&& other) noexcept;

    void swap(ShCoefficients& other) noexcept;
    void resize(size_t size);

    const float& operator[](size_t index) const { return this->data()[index]; }
    float& operator[](size_t index) { return this->data()[index]; }

    float* data() noexcept {
        if (auto* heap = std::get_if<Heap>(&this->storage_)) {
            return heap->get();
        }
        return std::get<Inline>(this->storage_).data();
    }
    const float* data() const noexcept {
        if (const auto* heap = std::get_if<Heap>(&this->storage_)) {
            return heap->get();
        }
        return std::get<Inline>(this->storage_).data();
    }
    size_t size() const noexcept { return this->size_; }

    ~ShCoefficients() noexcept;

private:
    using Inline = std::array<float, 3>;
    using Heap = std::unique_ptr<float[]>;
    size_t size_ = 0;
    std::variant<Inline, Heap> storage_ { Inline {} };
};

struct Gaussian {
    Eigen::Vector3f mean = Eigen::Vector3f::Zero();
    Eigen::Vector3f scale = Eigen::Vector3f::Zero();
    float opacity = 0;
    Eigen::Quaternionf rotation = Eigen::Quaternionf::Identity();
    ShCoefficients sh;

    Gaussian() = default;
    explicit Gaussian(uint32_t sh_degree);

    float& attribute(size_t index) { return field(*this, index); }
    const float& attribute(size_t index) const { return field(*this, index); }
    Eigen::Matrix3f covariance() const;
    static Eigen::Matrix3f covariance(const Eigen::Vector3f& scale, const Eigen::Quaternionf& rotation) {
        Eigen::Matrix3f s = Eigen::Matrix3f::Identity();
        s(0, 0) = scale.x();
        s(1, 1) = scale.y();
        s(2, 2) = scale.z();
        const auto r = rotation.toRotationMatrix();
        const Eigen::Matrix3f t = r * s;
        return t * t.transpose();
    }
    void set_covariance(const Eigen::Matrix3f& covariance);
    Eigen::AlignedBox3f bounding_box(float k = 3.0f) const;
    static Eigen::AlignedBox3f bounding_box(
        const Eigen::Vector3f& mean,
        const Eigen::Vector3f& scale,
        const Eigen::Quaternionf& rotation,
        float k = 3.0f
    ) {
        const Eigen::Matrix3f matrix = rotation.toRotationMatrix();
        const Eigen::Vector3f extent = k * (matrix.cwiseAbs2() * scale.cwiseAbs2()).cwiseSqrt();
        return Eigen::AlignedBox3f(mean - extent, mean + extent);
    }
    bool validate(float opacity_prune = 0.0f) const;
    float area() const;
    static float area(const Eigen::Vector3f& scale) {
        constexpr float P = 1.6075f;
        const Eigen::Vector3f abs_scale = scale.cwiseAbs();
        const auto numerator = std::pow(abs_scale.x() * abs_scale.y(), P) +
                               std::pow(abs_scale.x() * abs_scale.z(), P) +
                               std::pow(abs_scale.y() * abs_scale.z(), P);
        return 4.0f * std::numbers::pi_v<float> * std::pow(numerator / 3.0f, 1.0f / P);
    }

private:
    template<typename T>
    static std::conditional_t<std::is_const_v<T>, const float&, float&> field(T& point, size_t index) {
        if (index < ScaleX) {
            return point.mean[index];
        }
        if (index < QuatX) {
            return point.scale[index - ScaleX];
        }
        if (index < Red) {
            return point.rotation.coeffs()[index - QuatX];
        }
        if (index < Alpha) {
            return point.sh[index - Red];
        }
        if (index == Alpha) {
            return point.opacity;
        }
        return point.sh[index - ShOffset + 3];
    }
};

class SplatChunkReadView {
public:
    SplatChunkReadView() = default;
    SplatChunkReadView(
        size_t start_row,
        size_t count,
        uint32_t sh_degree,
        storage::PartitionReadLease hot,
        storage::PartitionReadLease shape,
        storage::PartitionReadLease color,
        storage::PartitionReadLease sh
    ) noexcept;
    SplatChunkReadView(const SplatChunkReadView&) = delete;
    SplatChunkReadView& operator=(const SplatChunkReadView&) = delete;
    SplatChunkReadView(SplatChunkReadView&&) noexcept = default;
    SplatChunkReadView& operator=(SplatChunkReadView&&) noexcept = default;
    ~SplatChunkReadView() noexcept = default;

    size_t start_row() const noexcept { return this->start_row_; }
    size_t count() const noexcept { return this->count_; }
    uint32_t sh_degree() const noexcept { return this->sh_degree_; }
    size_t sh_count() const noexcept { return SH_COUNTS[this->sh_degree_]; }

    std::span<const float> x() const noexcept {
        return this->hot_ ? this->hot_.column<float>(0) : std::span<const float> {};
    }
    std::span<const float> y() const noexcept {
        return this->hot_ ? this->hot_.column<float>(1) : std::span<const float> {};
    }
    std::span<const float> z() const noexcept {
        return this->hot_ ? this->hot_.column<float>(2) : std::span<const float> {};
    }
    std::span<const float> alpha() const noexcept {
        return this->hot_ ? this->hot_.column<float>(3) : std::span<const float> {};
    }

    std::span<const float> scale_x() const noexcept {
        return this->shape_ ? this->shape_.column<float>(0) : std::span<const float> {};
    }
    std::span<const float> scale_y() const noexcept {
        return this->shape_ ? this->shape_.column<float>(1) : std::span<const float> {};
    }
    std::span<const float> scale_z() const noexcept {
        return this->shape_ ? this->shape_.column<float>(2) : std::span<const float> {};
    }
    std::span<const float> quat_x() const noexcept {
        return this->shape_ ? this->shape_.column<float>(3) : std::span<const float> {};
    }
    std::span<const float> quat_y() const noexcept {
        return this->shape_ ? this->shape_.column<float>(4) : std::span<const float> {};
    }
    std::span<const float> quat_z() const noexcept {
        return this->shape_ ? this->shape_.column<float>(5) : std::span<const float> {};
    }
    std::span<const float> quat_w() const noexcept {
        return this->shape_ ? this->shape_.column<float>(6) : std::span<const float> {};
    }

    std::span<const float> red() const noexcept {
        return this->color_ ? this->color_.column<float>(0) : std::span<const float> {};
    }
    std::span<const float> green() const noexcept {
        return this->color_ ? this->color_.column<float>(1) : std::span<const float> {};
    }
    std::span<const float> blue() const noexcept {
        return this->color_ ? this->color_.column<float>(2) : std::span<const float> {};
    }

    std::span<const float> sh_rest() const noexcept {
        return this->sh_ ? this->sh_.tuples<float>() : std::span<const float> {};
    }
    std::span<const float> sh_row(size_t local_index) const noexcept {
        const size_t stride = this->sh_count();
        if (!this->sh_ || stride == 0) {
            return {};
        }
        return this->sh_.tuples<float>().subspan(local_index * stride, stride);
    }

    float attribute(size_t local_index, size_t attr) const noexcept;
    Gaussian get(size_t local_index) const;

private:
    size_t start_row_ = 0;
    size_t count_ = 0;
    uint32_t sh_degree_ = 0;
    storage::PartitionReadLease hot_;
    storage::PartitionReadLease shape_;
    storage::PartitionReadLease color_;
    storage::PartitionReadLease sh_;
};

class SplatChunkWriteView {
public:
    SplatChunkWriteView() = default;
    SplatChunkWriteView(
        size_t start_row,
        size_t count,
        uint32_t sh_degree,
        storage::PartitionWriteLease hot,
        storage::PartitionWriteLease shape,
        storage::PartitionWriteLease color,
        storage::PartitionWriteLease sh
    ) noexcept;
    SplatChunkWriteView(const SplatChunkWriteView&) = delete;
    SplatChunkWriteView& operator=(const SplatChunkWriteView&) = delete;
    SplatChunkWriteView(SplatChunkWriteView&&) noexcept = default;
    SplatChunkWriteView& operator=(SplatChunkWriteView&&) noexcept = default;
    ~SplatChunkWriteView() noexcept = default;

    size_t start_row() const noexcept { return this->start_row_; }
    size_t count() const noexcept { return this->count_; }
    uint32_t sh_degree() const noexcept { return this->sh_degree_; }
    size_t sh_count() const noexcept { return SH_COUNTS[this->sh_degree_]; }

    std::span<float> x() noexcept { return this->hot_ ? this->hot_.column<float>(0) : std::span<float> {}; }
    std::span<float> y() noexcept { return this->hot_ ? this->hot_.column<float>(1) : std::span<float> {}; }
    std::span<float> z() noexcept { return this->hot_ ? this->hot_.column<float>(2) : std::span<float> {}; }
    std::span<float> alpha() noexcept { return this->hot_ ? this->hot_.column<float>(3) : std::span<float> {}; }

    std::span<float> scale_x() noexcept { return this->shape_ ? this->shape_.column<float>(0) : std::span<float> {}; }
    std::span<float> scale_y() noexcept { return this->shape_ ? this->shape_.column<float>(1) : std::span<float> {}; }
    std::span<float> scale_z() noexcept { return this->shape_ ? this->shape_.column<float>(2) : std::span<float> {}; }
    std::span<float> quat_x() noexcept { return this->shape_ ? this->shape_.column<float>(3) : std::span<float> {}; }
    std::span<float> quat_y() noexcept { return this->shape_ ? this->shape_.column<float>(4) : std::span<float> {}; }
    std::span<float> quat_z() noexcept { return this->shape_ ? this->shape_.column<float>(5) : std::span<float> {}; }
    std::span<float> quat_w() noexcept { return this->shape_ ? this->shape_.column<float>(6) : std::span<float> {}; }

    std::span<float> red() noexcept { return this->color_ ? this->color_.column<float>(0) : std::span<float> {}; }
    std::span<float> green() noexcept { return this->color_ ? this->color_.column<float>(1) : std::span<float> {}; }
    std::span<float> blue() noexcept { return this->color_ ? this->color_.column<float>(2) : std::span<float> {}; }

    std::span<float> sh_rest() noexcept { return this->sh_ ? this->sh_.tuples<float>() : std::span<float> {}; }
    std::span<float> sh_row(size_t local_index) noexcept {
        const size_t stride = this->sh_count();
        if (!this->sh_ || stride == 0) {
            return {};
        }
        return this->sh_.tuples<float>().subspan(local_index * stride, stride);
    }

    void set_attribute(size_t local_index, size_t attr, float value) noexcept;
    void set(size_t local_index, const Gaussian& point) noexcept;

private:
    size_t start_row_ = 0;
    size_t count_ = 0;
    uint32_t sh_degree_ = 0;
    storage::PartitionWriteLease hot_;
    storage::PartitionWriteLease shape_;
    storage::PartitionWriteLease color_;
    storage::PartitionWriteLease sh_;
};

struct Splat {
    static constexpr size_t PAGE_ROWS = 65536;
    static constexpr size_t PAGE_SHIFT = 16;
    static constexpr size_t PAGE_MASK = PAGE_ROWS - 1;

    Eigen::AlignedBox3f bounding_box;
    uint32_t sh_degree = 0;
    std::vector<size_t> block_offsets;
    std::vector<size_t> block_counts;

    Splat();
    Splat(size_t count, uint32_t sh_degree, std::shared_ptr<storage::TieredCache> cache = nullptr);
    Splat(const Splat& other) = default; // Zero-copy COW via TieredTable
    Splat(Splat&& other) noexcept = default;
    Splat& operator=(const Splat& other) = default;
    Splat& operator=(Splat&& other) noexcept = default;

    size_t size() const noexcept { return this->table_.row_count(); }
    bool empty() const noexcept { return this->table_.empty(); }
    size_t sh_count() const noexcept { return SH_COUNTS[this->sh_degree]; }
    size_t attribute_count() const noexcept { return ShOffset + this->sh_count(); }

    size_t page_count() const noexcept { return this->table_.page_count(); }
    size_t page_row_offset(size_t page_index) const noexcept { return page_index * PAGE_ROWS; }
    size_t page_row_count(size_t page_index) const noexcept { return this->table_.page_valid_rows(page_index); }

    void resize(size_t count);
    void resize(size_t count, uint32_t new_sh_degree);
    void clear();

    SplatChunkReadView pin_read_chunk(
        size_t page_index,
        uint32_t column_mask = ColAll,
        storage::PinHint hint = storage::PinHint::Normal
    ) const;
    SplatChunkWriteView pin_write_chunk(
        size_t page_index,
        uint32_t column_mask = ColAll,
        bool overwrite_full_page = false,
        storage::PinHint hint = storage::PinHint::Normal
    );

    // Convenient row/scalar accessors (for unit tests, sparse patches, small active blocks)
    Gaussian get(size_t index) const;
    void set(size_t index, const Gaussian& point);
    float attribute(size_t index, size_t attr) const;
    void set_attribute(size_t index, size_t attr, float value);
    Eigen::Vector3f mean(size_t index) const;
    void set_mean(size_t index, const Eigen::Vector3f& value);
    Eigen::Vector3f scale(size_t index) const;
    void set_scale(size_t index, const Eigen::Vector3f& value);
    Eigen::Quaternionf rotation(size_t index) const;
    void set_rotation(size_t index, const Eigen::Quaternionf& value);
    float opacity(size_t index) const;
    void set_opacity(size_t index, float value);

    // Lifecycle & residency tiering
    void demote_to_archive() { this->table_.set_tier_override(storage::ResidencyTier::Archive); }
    void restore_default_tiers() { this->table_.set_tier_override(std::nullopt); }
    uint64_t partition_identity(size_t partition_index = 0) const noexcept {
        return reinterpret_cast<std::uintptr_t>(this->table_.share_page_block(partition_index, 0).get());
    }

    storage::TieredTable& table() noexcept { return this->table_; }
    const storage::TieredTable& table() const noexcept { return this->table_; }

    void limit_sh_degree(uint32_t maximum);
    Splat select(std::span<const uint32_t> indices) const&;
    Splat select(std::span<const uint32_t> indices) &&;
    void prepare_lod();

    void compute_bounding_box();
    void compute_compact_bounding_box();

private:
    storage::TieredTable table_;
};

Splat combine(std::vector<Splat>&& source, bool minimum_sh = false);
Eigen::AlignedBox3f bounds(const Splat& splat);
Eigen::AlignedBox3f bounds(const Splat& splat, std::span<const uint32_t> indices);
Eigen::AlignedBox3f dense_bounds(const Splat& splat, float ratio = 0.98f);
std::vector<uint32_t> morton_order(const Splat& splat);
} // namespace splat_transform::splat
