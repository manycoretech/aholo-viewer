export module splat_transform.splat.data;

import std;
import splat_transform.third_party.eigen;
import splat_transform.utility;
import splat_transform.storage;

namespace splat_transform::splat {

export inline constexpr float SH_C0 = 0.28209479177387814f;
export inline constexpr std::array<size_t, 5> SH_COUNTS { 0, 9, 24, 45, 72 };
export inline constexpr uint32_t MAX_SH_DEGREE = static_cast<uint32_t>(SH_COUNTS.size() - 1);
export inline constexpr float OPACITY_PRUNE_THRESHOLD = 0.005f;
export inline constexpr size_t MAX_REDUCE_STEPS = 20;

export enum Attribute : size_t {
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

export enum ColumnMask : uint32_t {
    ColNone = 0,
    ColHot = 1u << 0,   // Partition 0: X, Y, Z, Alpha (SoA)
    ColShape = 1u << 1, // Partition 1: ScaleX..Z, QuatX..W (SoA, QuatW default = 1.0f)
    ColColor = 1u << 2, // Partition 2: Red, Green, Blue (SoA, DC sh[0..2])
    ColSH = 1u << 3,    // Partition 3: Higher-order SH sh[3..3+sh_count) (RowMajorTuple float[sh_count])
    ColGeometry = ColHot | ColShape,
    ColBase = ColGeometry | ColColor,
    ColAll = ColBase | ColSH
};

export class ShCoefficients {
public:
    ShCoefficients() noexcept = default;
    explicit ShCoefficients(size_t size) : size_(size) {
        if (size > 3) {
            this->storage_.emplace<Heap>(std::make_unique<float[]>(size));
        }
    }

    ShCoefficients(const ShCoefficients& other) : ShCoefficients(other.size_) {
        std::copy_n(other.data(), this->size_, this->data());
    }

    ShCoefficients(ShCoefficients&& other) noexcept
        : size_(std::exchange(other.size_, 0)), storage_(std::move(other.storage_)) {
        other.storage_.emplace<Inline>();
    }

    ShCoefficients& operator=(const ShCoefficients& other) {
        if (this != &other) {
            ShCoefficients copy(other);
            this->swap(copy);
        }
        return *this;
    }

    ShCoefficients& operator=(ShCoefficients&& other) noexcept {
        if (this != &other) {
            this->size_ = std::exchange(other.size_, 0);
            this->storage_ = std::move(other.storage_);
            other.storage_.emplace<Inline>();
        }
        return *this;
    }

    void swap(ShCoefficients& other) noexcept {
        std::swap(this->size_, other.size_);
        this->storage_.swap(other.storage_);
    }

    void resize(size_t size) {
        if (size == this->size_) {
            return;
        }
        ShCoefficients replacement(size);
        std::copy_n(this->data(), std::min(this->size_, size), replacement.data());
        this->swap(replacement);
    }

    template<typename Self>
    auto&& operator[](this Self&& self, size_t index) noexcept {
        return std::forward_like<Self>(self.data()[index]);
    }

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

    ~ShCoefficients() noexcept = default;

private:
    using Inline = std::array<float, 3>;
    using Heap = std::unique_ptr<float[]>;
    size_t size_ = 0;
    std::variant<Inline, Heap> storage_ { Inline {} };
};

export struct Gaussian {
    Eigen::Vector3f mean = Eigen::Vector3f::Zero();
    Eigen::Vector3f scale = Eigen::Vector3f::Zero();
    float opacity = 0;
    Eigen::Quaternionf rotation = Eigen::Quaternionf::Identity();
    ShCoefficients sh;

    Gaussian() = default;

    explicit Gaussian(uint32_t sh_degree) {
        if (sh_degree > MAX_SH_DEGREE) {
            throw std::runtime_error("Unsupported SH degree");
        }
        this->sh = ShCoefficients(3 + SH_COUNTS[sh_degree]);
    }

    template<typename Self>
    auto&& attribute(this Self&& self, size_t index) noexcept {
        if (index < ScaleX) {
            return std::forward_like<Self>(self.mean[static_cast<Eigen::Index>(index)]);
        }
        if (index < QuatX) {
            return std::forward_like<Self>(self.scale[static_cast<Eigen::Index>(index - ScaleX)]);
        }
        if (index < Red) {
            return std::forward_like<Self>(self.rotation.coeffs()[static_cast<Eigen::Index>(index - QuatX)]);
        }
        if (index < Alpha) {
            return std::forward_like<Self>(self.sh[index - Red]);
        }
        if (index == Alpha) {
            return std::forward_like<Self>(self.opacity);
        }
        return std::forward_like<Self>(self.sh[index - ShOffset + 3]);
    }

    Eigen::Matrix3f covariance() const {
        return covariance(this->scale, this->rotation);
    }

    static Eigen::Matrix3f covariance(const Eigen::Vector3f& scale, const Eigen::Quaternionf& rotation) {
        Eigen::Matrix3f s = Eigen::Matrix3f::Identity();
        s(0, 0) = scale.x();
        s(1, 1) = scale.y();
        s(2, 2) = scale.z();
        const auto r = rotation.toRotationMatrix();
        const Eigen::Matrix3f t = r * s;
        return t * t.transpose();
    }

    void set_covariance(const Eigen::Matrix3f& covariance) {
        auto matrix = covariance;
        Eigen::SelfAdjointEigenSolver<Eigen::Matrix3f> eigen_solver(matrix);
        auto eigen_values = eigen_solver.eigenvalues();
        auto eigen_vectors = eigen_solver.eigenvectors();

        if (eigen_values.hasNaN()) {
            throw std::runtime_error("Found Nans in covariance decomposing!");
        }

        for (int iter = 0;
            iter < 16 && (eigen_values[0] == 0.0f || eigen_values[1] == 0.0f || eigen_values[2] == 0.0f);
            ++iter) {
            matrix(0, 0) += std::max(std::abs(matrix(0, 0)) * 0.0001f, std::numeric_limits<float>::epsilon());
            matrix(1, 1) += std::max(std::abs(matrix(1, 1)) * 0.0001f, std::numeric_limits<float>::epsilon());
            matrix(2, 2) += std::max(std::abs(matrix(2, 2)) * 0.0001f, std::numeric_limits<float>::epsilon());

            Eigen::SelfAdjointEigenSolver<Eigen::Matrix3f> eigen_solver2(matrix);
            eigen_values = eigen_solver2.eigenvalues();
            eigen_vectors = eigen_solver2.eigenvectors();
        }
        if (eigen_values.hasNaN()) {
            throw std::runtime_error("Found Nans in covariance decomposing!");
        }

        auto v1 = eigen_vectors.col(0);
        auto v2 = eigen_vectors.col(1);
        auto v3 = eigen_vectors.col(2);

        auto orientation = v1.cross(v2);

        if (orientation.dot(v3) < 0) {
            eigen_vectors.col(2) *= -1;
        }

        const float a = std::sqrt(std::abs(eigen_values.x()));
        const float b = std::sqrt(std::abs(eigen_values.y()));
        const float c = std::sqrt(std::abs(eigen_values.z()));

        this->scale = { a, b, c };
        this->rotation = Eigen::Quaternionf(eigen_vectors);
        this->rotation.normalize();
    }

    Eigen::AlignedBox3f bounding_box(float k = 3.0f) const {
        return bounding_box(this->mean, this->scale, this->rotation, k);
    }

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

    bool validate(float opacity_prune = 0.0f) const {
        return this->scale.allFinite() && this->scale.cwiseGreater(0.0f).all() && std::isfinite(this->opacity) &&
               this->opacity >= opacity_prune;
    }

    float area() const {
        return area(this->scale);
    }

    static float area(const Eigen::Vector3f& scale) {
        constexpr float P = 1.6075f;
        const Eigen::Vector3f abs_scale = scale.cwiseAbs();
        const auto numerator = std::pow(abs_scale.x() * abs_scale.y(), P) +
                               std::pow(abs_scale.x() * abs_scale.z(), P) +
                               std::pow(abs_scale.y() * abs_scale.z(), P);
        return 4.0f * std::numbers::pi_v<float> * std::pow(numerator / 3.0f, 1.0f / P);
    }
};

export template<bool Writable>
class SplatChunkView {
public:
    using Lease = storage::PartitionLease<Writable>;
    using Value = std::conditional_t<Writable, float, const float>;

    SplatChunkView() = default;
    SplatChunkView(
        size_t start_row,
        size_t count,
        uint32_t sh_degree,
        Lease hot,
        Lease shape,
        Lease color,
        Lease sh
    ) noexcept
        : start_row_(start_row),
          count_(count),
          sh_degree_(sh_degree),
          hot_(std::move(hot)),
          shape_(std::move(shape)),
          color_(std::move(color)),
          sh_(std::move(sh)) {}
    SplatChunkView(const SplatChunkView&) = delete;
    SplatChunkView& operator=(const SplatChunkView&) = delete;
    SplatChunkView(SplatChunkView&&) noexcept = default;
    SplatChunkView& operator=(SplatChunkView&&) noexcept = default;
    ~SplatChunkView() noexcept = default;

    size_t start_row() const noexcept { return this->start_row_; }
    size_t count() const noexcept { return this->count_; }
    uint32_t sh_degree() const noexcept { return this->sh_degree_; }
    size_t sh_count() const noexcept { return SH_COUNTS[this->sh_degree_]; }

    std::span<Value> x() const noexcept { return this->hot_ ? this->hot_.template column<float>(0) : std::span<Value> {}; }
    std::span<Value> y() const noexcept { return this->hot_ ? this->hot_.template column<float>(1) : std::span<Value> {}; }
    std::span<Value> z() const noexcept { return this->hot_ ? this->hot_.template column<float>(2) : std::span<Value> {}; }
    std::span<Value> alpha() const noexcept { return this->hot_ ? this->hot_.template column<float>(3) : std::span<Value> {}; }

    std::span<Value> scale_x() const noexcept { return this->shape_ ? this->shape_.template column<float>(0) : std::span<Value> {}; }
    std::span<Value> scale_y() const noexcept { return this->shape_ ? this->shape_.template column<float>(1) : std::span<Value> {}; }
    std::span<Value> scale_z() const noexcept { return this->shape_ ? this->shape_.template column<float>(2) : std::span<Value> {}; }
    std::span<Value> quat_x() const noexcept { return this->shape_ ? this->shape_.template column<float>(3) : std::span<Value> {}; }
    std::span<Value> quat_y() const noexcept { return this->shape_ ? this->shape_.template column<float>(4) : std::span<Value> {}; }
    std::span<Value> quat_z() const noexcept { return this->shape_ ? this->shape_.template column<float>(5) : std::span<Value> {}; }
    std::span<Value> quat_w() const noexcept { return this->shape_ ? this->shape_.template column<float>(6) : std::span<Value> {}; }

    std::span<Value> red() const noexcept { return this->color_ ? this->color_.template column<float>(0) : std::span<Value> {}; }
    std::span<Value> green() const noexcept { return this->color_ ? this->color_.template column<float>(1) : std::span<Value> {}; }
    std::span<Value> blue() const noexcept { return this->color_ ? this->color_.template column<float>(2) : std::span<Value> {}; }

    std::span<Value> sh_rest() const noexcept { return this->sh_ ? this->sh_.template tuples<float>() : std::span<Value> {}; }
    std::span<Value> sh_row(size_t local_index) const noexcept {
        const size_t stride = this->sh_count();
        if (!this->sh_ || stride == 0) {
            return {};
        }
        return this->sh_.template tuples<float>().subspan(local_index * stride, stride);
    }

    float attribute(size_t local_index, size_t attr) const noexcept {
        if (attr < ShOffset) {
            const auto col = this->scalar_column(attr);
            if (!col.empty()) {
                return col[local_index];
            }
            return attr == QuatW ? 1.0f : 0.0f;
        }
        const size_t sh_index = attr - ShOffset;
        if (this->sh_ && sh_index < this->sh_count()) {
            return this->sh_row(local_index)[sh_index];
        }
        return 0.0f;
    }

    Gaussian get(size_t local_index) const {
        Gaussian point(this->sh_degree_);
        if (this->hot_) {
            point.mean = Eigen::Vector3f(this->x()[local_index], this->y()[local_index], this->z()[local_index]);
            point.opacity = this->alpha()[local_index];
        }
        if (this->shape_) {
            point.scale = Eigen::Vector3f(
                this->scale_x()[local_index], this->scale_y()[local_index], this->scale_z()[local_index]
            );
            point.rotation.coeffs() = Eigen::Vector4f(
                this->quat_x()[local_index], this->quat_y()[local_index], this->quat_z()[local_index],
                this->quat_w()[local_index]
            );
        }
        if (this->color_) {
            point.sh[0] = this->red()[local_index];
            point.sh[1] = this->green()[local_index];
            point.sh[2] = this->blue()[local_index];
        }
        if (this->sh_ && this->sh_count() > 0) {
            const auto row = this->sh_row(local_index);
            std::copy_n(row.data(), row.size(), point.sh.data() + 3);
        }
        return point;
    }

    void set_attribute(size_t local_index, size_t attr, float value) noexcept
        requires(Writable)
    {
        if (attr < ShOffset) {
            const auto col = this->scalar_column(attr);
            if (!col.empty()) {
                col[local_index] = value;
            }
            return;
        }
        const size_t sh_index = attr - ShOffset;
        if (this->sh_ && sh_index < this->sh_count()) {
            this->sh_row(local_index)[sh_index] = value;
        }
    }

    void set(size_t local_index, const Gaussian& point) noexcept
        requires(Writable)
    {
        if (this->hot_) {
            this->x()[local_index] = point.mean.x();
            this->y()[local_index] = point.mean.y();
            this->z()[local_index] = point.mean.z();
            this->alpha()[local_index] = point.opacity;
        }
        if (this->shape_) {
            this->scale_x()[local_index] = point.scale.x();
            this->scale_y()[local_index] = point.scale.y();
            this->scale_z()[local_index] = point.scale.z();
            const auto coeffs = point.rotation.coeffs();
            this->quat_x()[local_index] = coeffs[0];
            this->quat_y()[local_index] = coeffs[1];
            this->quat_z()[local_index] = coeffs[2];
            this->quat_w()[local_index] = coeffs[3];
        }
        if (this->color_) {
            this->red()[local_index] = point.sh.size() > 0 ? point.sh[0] : 0.0f;
            this->green()[local_index] = point.sh.size() > 1 ? point.sh[1] : 0.0f;
            this->blue()[local_index] = point.sh.size() > 2 ? point.sh[2] : 0.0f;
        }
        if (this->sh_ && this->sh_count() > 0) {
            auto row = this->sh_row(local_index);
            const size_t available = point.sh.size() > 3 ? std::min(row.size(), point.sh.size() - 3) : 0uz;
            if (available > 0) {
                std::copy_n(point.sh.data() + 3, available, row.data());
            }
            if (available < row.size()) {
                std::fill_n(row.data() + available, row.size() - available, 0.0f);
            }
        }
    }

private:
    std::span<Value> scalar_column(size_t attr) const noexcept {
        switch (attr) {
        case X:
            return this->x();
        case Y:
            return this->y();
        case Z:
            return this->z();
        case ScaleX:
            return this->scale_x();
        case ScaleY:
            return this->scale_y();
        case ScaleZ:
            return this->scale_z();
        case QuatX:
            return this->quat_x();
        case QuatY:
            return this->quat_y();
        case QuatZ:
            return this->quat_z();
        case QuatW:
            return this->quat_w();
        case Red:
            return this->red();
        case Green:
            return this->green();
        case Blue:
            return this->blue();
        case Alpha:
            return this->alpha();
        default:
            return {};
        }
    }

    size_t start_row_ = 0;
    size_t count_ = 0;
    uint32_t sh_degree_ = 0;
    Lease hot_;
    Lease shape_;
    Lease color_;
    Lease sh_;
};

export using SplatChunkReadView = SplatChunkView<false>;
export using SplatChunkWriteView = SplatChunkView<true>;

inline constexpr size_t SPLAT_PAGE_ROWS = 65536;

storage::TableSchema make_splat_schema(uint32_t sh_degree) {
    if (sh_degree > MAX_SH_DEGREE) {
        throw std::runtime_error("Unsupported SH degree");
    }
    storage::TableSchema schema;
    schema.preferred_page_rows = static_cast<uint32_t>(SPLAT_PAGE_ROWS);
    schema.fields.reserve(sh_degree > 0 ? 15 : 14);

    // Partition 0: Hot spatial & opacity (16 B/row)
    for (const char* name : { "x", "y", "z", "alpha" }) {
        schema.fields.push_back(
            storage::FieldDesc {
                .name = name,
                .type = storage::ElementType::Float32,
                .arity = 1,
                .tier = storage::ResidencyTier::Hot,
                .pattern = storage::AccessPattern::ColumnarSoA,
                .partition_group = 0 }
        );
    }

    // Partition 1: Warm shape (28 B/row; quat_w defaults to 1.0f for identity quaternion)
    for (const char* name : { "scale_x", "scale_y", "scale_z", "quat_x", "quat_y", "quat_z" }) {
        schema.fields.push_back(
            storage::FieldDesc {
                .name = name,
                .type = storage::ElementType::Float32,
                .arity = 1,
                .tier = storage::ResidencyTier::Warm,
                .pattern = storage::AccessPattern::ColumnarSoA,
                .partition_group = 1 }
        );
    }
    {
        storage::FieldDesc quat_w {
            .name = "quat_w",
            .type = storage::ElementType::Float32,
            .arity = 1,
            .tier = storage::ResidencyTier::Warm,
            .pattern = storage::AccessPattern::ColumnarSoA,
            .partition_group = 1
        };
        quat_w.with_default<float>(1.0f);
        schema.fields.push_back(std::move(quat_w));
    }

    // Partition 2: Warm base DC color (12 B/row)
    for (const char* name : { "red", "green", "blue" }) {
        schema.fields.push_back(
            storage::FieldDesc {
                .name = name,
                .type = storage::ElementType::Float32,
                .arity = 1,
                .tier = storage::ResidencyTier::Warm,
                .pattern = storage::AccessPattern::ColumnarSoA,
                .partition_group = 2 }
        );
    }

    // Partition 3: Cold higher-order SH (only when sh_degree > 0)
    if (sh_degree > 0) {
        schema.fields.push_back(
            storage::FieldDesc {
                .name = "sh_rest",
                .type = storage::ElementType::Float32,
                .arity = static_cast<uint32_t>(SH_COUNTS[sh_degree]),
                .tier = storage::ResidencyTier::Cold,
                .pattern = storage::AccessPattern::RowMajorTuple,
                .partition_group = 3 }
        );
    }

    return schema;
}

bool schema_matches(const storage::TieredTable& table, uint32_t sh_degree) noexcept {
    const size_t expected_partitions = sh_degree > 0 ? 4 : 3;
    if (table.partition_count() != expected_partitions) {
        return false;
    }
    if (sh_degree > 0) {
        const auto& partitions = table.layout().partitions;
        if (partitions.size() < 4 || partitions[3].fields.empty()) {
            return false;
        }
        return partitions[3].fields[0].arity == SH_COUNTS[sh_degree];
    }
    return true;
}

export constexpr uint32_t attribute_column_mask(size_t attr) noexcept {
    if (attr < ScaleX || attr == Alpha) {
        return ColHot;
    }
    if (attr < Red) {
        return ColShape;
    }
    if (attr < Alpha) {
        return ColColor;
    }
    return ColSH;
}

struct SelectionProfile {
    bool is_identity = true;
    bool non_decreasing = true;
    bool strictly_increasing = true;
};

SelectionProfile classify_selection_indices(std::span<const uint32_t> indices, size_t src_size) {
    SelectionProfile profile;
    profile.is_identity = (indices.size() == src_size);
    for (size_t i = 0; i < indices.size(); ++i) {
        const uint32_t idx = indices[i];
        if (idx >= src_size) {
            throw std::out_of_range("Splat selection index out of range");
        }
        if (idx != i) {
            profile.is_identity = false;
        }
        if (i > 0) {
            if (idx <= indices[i - 1]) {
                profile.strictly_increasing = false;
            }
            if (idx < indices[i - 1]) {
                profile.non_decreasing = false;
            }
        }
    }
    return profile;
}

void copy_partition_row(
    const storage::PartitionPlan& plan,
    const storage::PartitionReadLease& src,
    size_t src_local,
    storage::PartitionWriteLease& dst,
    size_t dst_local
) noexcept {
    if (plan.layout == storage::AccessPattern::ColumnarSoA) {
        const size_t field_count = plan.fields.size();
        for (size_t f = 0; f < field_count; ++f) {
            dst.column<float>(f)[dst_local] = src.column<float>(f)[src_local];
        }
    } else {
        const size_t stride = plan.row_stride_bytes / sizeof(float);
        const auto src_tuples = src.tuples<float>();
        auto dst_tuples = dst.tuples<float>();
        std::copy_n(src_tuples.data() + src_local * stride, stride, dst_tuples.data() + dst_local * stride);
    }
}

void copy_partition_row_in_page(
    const storage::PartitionPlan& plan,
    storage::PartitionWriteLease& lease,
    size_t src_local,
    size_t dst_local
) noexcept {
    if (plan.layout == storage::AccessPattern::ColumnarSoA) {
        const size_t field_count = plan.fields.size();
        for (size_t f = 0; f < field_count; ++f) {
            auto col = lease.column<float>(f);
            col[dst_local] = col[src_local];
        }
    } else {
        const size_t stride = plan.row_stride_bytes / sizeof(float);
        auto tuples = lease.tuples<float>();
        std::copy_n(tuples.data() + src_local * stride, stride, tuples.data() + dst_local * stride);
    }
}

export struct Splat {
    static constexpr size_t PAGE_ROWS = SPLAT_PAGE_ROWS;
    static constexpr size_t PAGE_SHIFT = 16;
    static constexpr size_t PAGE_MASK = PAGE_ROWS - 1;

    Eigen::AlignedBox3f bounding_box;
    uint32_t sh_degree = 0;
    std::vector<size_t> block_offsets;
    std::vector<size_t> block_counts;

    Splat() = default;
    Splat(size_t count, uint32_t degree, std::shared_ptr<storage::TieredCache> cache = nullptr) : sh_degree(degree) {
        if (degree > MAX_SH_DEGREE || count > std::numeric_limits<uint32_t>::max()) {
            throw std::runtime_error("Unsupported splat size or SH degree");
        }
        this->table_ = storage::TieredTable(make_splat_schema(degree), count, std::move(cache));
    }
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

    void resize(size_t count) {
        if (this->sh_degree > MAX_SH_DEGREE || count > std::numeric_limits<uint32_t>::max()) {
            throw std::runtime_error("Unsupported splat size or SH degree");
        }
        if (!schema_matches(this->table_, this->sh_degree)) {
            if (this->table_.empty()) {
                this->table_ = storage::TieredTable(make_splat_schema(this->sh_degree), count, this->table_.cache());
                return;
            }
            this->resize(count, this->sh_degree);
            return;
        }
        this->table_.resize(count);
    }

    void resize(size_t count, uint32_t new_sh_degree) {
        if (new_sh_degree > MAX_SH_DEGREE || count > std::numeric_limits<uint32_t>::max()) {
            throw std::runtime_error("Unsupported splat size or SH degree");
        }
        if (this->table_.empty() || count == 0) {
            this->sh_degree = new_sh_degree;
            this->table_ = storage::TieredTable(make_splat_schema(new_sh_degree), count, this->table_.cache());
            if (count == 0) {
                this->block_offsets.clear();
                this->block_counts.clear();
                this->bounding_box = Eigen::AlignedBox3f();
            }
            return;
        }
        if (schema_matches(this->table_, new_sh_degree)) {
            this->sh_degree = new_sh_degree;
            this->resize(count);
            return;
        }
        const size_t old_count = this->size();
        if (count < old_count) {
            this->table_.resize(count);
        }
        if (new_sh_degree == 0) {
            this->table_.drop_tail_partitions(3);
            this->sh_degree = 0;
            if (count > old_count) {
                this->resize(count);
            }
            return;
        }

        const size_t common_rows = std::min(old_count, count);
        storage::TieredTable next(make_splat_schema(new_sh_degree), count, this->table_.cache());
        const size_t common_pages = (common_rows + PAGE_ROWS - 1) / PAGE_ROWS;

        // Share full pages (and trailing partial page if count == old_count) of Partitions 0..2 with zero copy.
        for (size_t part = 0; part < 3; ++part) {
            const auto& plan = next.layout().partitions[part];
            for (size_t page = 0; page < common_pages; ++page) {
                const size_t valid_rows = std::min(PAGE_ROWS, common_rows - page * PAGE_ROWS);
                if (valid_rows == PAGE_ROWS || count == common_rows) {
                    next.set_shared_page_block(part, page, this->table_.share_page_block(part, page));
                } else {
                    auto src_lease = this->table_.pin_read_partition(part, page, storage::PinHint::Streaming);
                    auto dst_lease = next.pin_write_partition(part, page, false, storage::PinHint::Streaming);
                    for (size_t f = 0; f < plan.fields.size(); ++f) {
                        std::copy_n(src_lease.column<float>(f).data(), valid_rows, dst_lease.column<float>(f).data());
                    }
                }
            }
        }

        // Stream Partition 3 (ColdSH) if old table had SH > 0; otherwise new Partition 3 stays lazy zero prototype.
        if (this->table_.partition_count() > 3) {
            const size_t old_sh = this->table_.layout().partitions[3].fields[0].arity;
            const size_t new_sh = SH_COUNTS[new_sh_degree];
            const size_t copy_sh = std::min(old_sh, new_sh);
            for (size_t page = 0; page < common_pages; ++page) {
                const size_t valid_rows = std::min(PAGE_ROWS, common_rows - page * PAGE_ROWS);
                auto src_lease = this->table_.pin_read_partition(3, page, storage::PinHint::Streaming);
                auto dst_lease = next.pin_write_partition(
                    3, page, valid_rows == PAGE_ROWS && count == common_rows, storage::PinHint::Streaming
                );
                const float* src_ptr = src_lease.tuples<float>().data();
                float* dst_ptr = dst_lease.tuples<float>().data();
                for (size_t r = 0; r < valid_rows; ++r) {
                    std::copy_n(src_ptr + r * old_sh, copy_sh, dst_ptr + r * new_sh);
                    if (new_sh > copy_sh) {
                        std::fill_n(dst_ptr + r * new_sh + copy_sh, new_sh - copy_sh, 0.0f);
                    }
                }
            }
        }

        this->table_ = std::move(next);
        this->sh_degree = new_sh_degree;
    }

    void clear() {
        this->table_.clear();
        this->block_offsets.clear();
        this->block_counts.clear();
        this->bounding_box = Eigen::AlignedBox3f();
    }

    SplatChunkReadView pin_read_chunk(
        size_t page_index, uint32_t column_mask = ColAll, storage::PinHint hint = storage::PinHint::Normal
    ) const {
        if (page_index >= this->page_count()) {
            throw std::out_of_range("Splat page index out of range");
        }
        const size_t start_row = this->page_row_offset(page_index);
        const size_t count = this->page_row_count(page_index);
        storage::PartitionReadLease hot;
        storage::PartitionReadLease shape;
        storage::PartitionReadLease color;
        storage::PartitionReadLease sh;
        if ((column_mask & ColHot) != 0) {
            hot = this->table_.pin_read_partition(0, page_index, hint);
        }
        if ((column_mask & ColShape) != 0) {
            shape = this->table_.pin_read_partition(1, page_index, hint);
        }
        if ((column_mask & ColColor) != 0) {
            color = this->table_.pin_read_partition(2, page_index, hint);
        }
        if ((column_mask & ColSH) != 0 && this->sh_degree > 0 && this->table_.partition_count() > 3) {
            sh = this->table_.pin_read_partition(3, page_index, hint);
        }
        return SplatChunkReadView(
            start_row, count, this->sh_degree, std::move(hot), std::move(shape), std::move(color), std::move(sh)
        );
    }

    SplatChunkWriteView pin_write_chunk(
        size_t page_index, uint32_t column_mask = ColAll, bool overwrite_full_page = false, storage::PinHint hint = storage::PinHint::Normal
    ) {
        if (page_index >= this->page_count()) {
            throw std::out_of_range("Splat page index out of range");
        }
        const size_t start_row = this->page_row_offset(page_index);
        const size_t count = this->page_row_count(page_index);
        storage::PartitionWriteLease hot;
        storage::PartitionWriteLease shape;
        storage::PartitionWriteLease color;
        storage::PartitionWriteLease sh;
        if ((column_mask & ColHot) != 0) {
            hot = this->table_.pin_write_partition(0, page_index, overwrite_full_page, hint);
        }
        if ((column_mask & ColShape) != 0) {
            shape = this->table_.pin_write_partition(1, page_index, overwrite_full_page, hint);
        }
        if ((column_mask & ColColor) != 0) {
            color = this->table_.pin_write_partition(2, page_index, overwrite_full_page, hint);
        }
        if ((column_mask & ColSH) != 0 && this->sh_degree > 0 && this->table_.partition_count() > 3) {
            sh = this->table_.pin_write_partition(3, page_index, overwrite_full_page, hint);
        }
        return SplatChunkWriteView(
            start_row, count, this->sh_degree, std::move(hot), std::move(shape), std::move(color), std::move(sh)
        );
    }

    // Convenient row/scalar accessors (for unit tests, sparse patches, small active blocks)
    Gaussian get(size_t index) const {
        if (index >= this->size()) {
            throw std::out_of_range("Splat index out of range");
        }
        return this->pin_read_chunk(index >> PAGE_SHIFT, ColAll).get(index & PAGE_MASK);
    }

    void set(size_t index, const Gaussian& point) {
        if (index >= this->size()) {
            throw std::out_of_range("Splat index out of range");
        }
        this->pin_write_chunk(index >> PAGE_SHIFT, ColAll, false).set(index & PAGE_MASK, point);
    }

    float attribute(size_t index, size_t attr) const {
        if (index >= this->size()) {
            throw std::out_of_range("Splat index out of range");
        }
        if (attr >= this->attribute_count()) {
            throw std::out_of_range("Splat attribute index out of range");
        }
        const uint32_t mask = attribute_column_mask(attr);
        return this->pin_read_chunk(index >> PAGE_SHIFT, mask).attribute(index & PAGE_MASK, attr);
    }

    void set_attribute(size_t index, size_t attr, float value) {
        if (index >= this->size()) {
            throw std::out_of_range("Splat index out of range");
        }
        if (attr >= this->attribute_count()) {
            throw std::out_of_range("Splat attribute index out of range");
        }
        const uint32_t mask = attribute_column_mask(attr);
        this->pin_write_chunk(index >> PAGE_SHIFT, mask, false).set_attribute(index & PAGE_MASK, attr, value);
    }

    Eigen::Vector3f mean(size_t index) const {
        if (index >= this->size()) {
            throw std::out_of_range("Splat index out of range");
        }
        const auto chunk = this->pin_read_chunk(index >> PAGE_SHIFT, ColHot);
        const size_t local = index & PAGE_MASK;
        return Eigen::Vector3f(chunk.x()[local], chunk.y()[local], chunk.z()[local]);
    }

    void set_mean(size_t index, const Eigen::Vector3f& value) {
        if (index >= this->size()) {
            throw std::out_of_range("Splat index out of range");
        }
        auto chunk = this->pin_write_chunk(index >> PAGE_SHIFT, ColHot, false);
        const size_t local = index & PAGE_MASK;
        chunk.x()[local] = value.x();
        chunk.y()[local] = value.y();
        chunk.z()[local] = value.z();
    }

    Eigen::Vector3f scale(size_t index) const {
        if (index >= this->size()) {
            throw std::out_of_range("Splat index out of range");
        }
        const auto chunk = this->pin_read_chunk(index >> PAGE_SHIFT, ColShape);
        const size_t local = index & PAGE_MASK;
        return Eigen::Vector3f(chunk.scale_x()[local], chunk.scale_y()[local], chunk.scale_z()[local]);
    }

    void set_scale(size_t index, const Eigen::Vector3f& value) {
        if (index >= this->size()) {
            throw std::out_of_range("Splat index out of range");
        }
        auto chunk = this->pin_write_chunk(index >> PAGE_SHIFT, ColShape, false);
        const size_t local = index & PAGE_MASK;
        chunk.scale_x()[local] = value.x();
        chunk.scale_y()[local] = value.y();
        chunk.scale_z()[local] = value.z();
    }

    Eigen::Quaternionf rotation(size_t index) const {
        if (index >= this->size()) {
            throw std::out_of_range("Splat index out of range");
        }
        const auto chunk = this->pin_read_chunk(index >> PAGE_SHIFT, ColShape);
        const size_t local = index & PAGE_MASK;
        Eigen::Quaternionf q;
        q.coeffs() = Eigen::Vector4f(
            chunk.quat_x()[local], chunk.quat_y()[local], chunk.quat_z()[local], chunk.quat_w()[local]
        );
        return q;
    }

    void set_rotation(size_t index, const Eigen::Quaternionf& value) {
        if (index >= this->size()) {
            throw std::out_of_range("Splat index out of range");
        }
        auto chunk = this->pin_write_chunk(index >> PAGE_SHIFT, ColShape, false);
        const size_t local = index & PAGE_MASK;
        const auto coeffs = value.coeffs();
        chunk.quat_x()[local] = coeffs[0];
        chunk.quat_y()[local] = coeffs[1];
        chunk.quat_z()[local] = coeffs[2];
        chunk.quat_w()[local] = coeffs[3];
    }

    float opacity(size_t index) const {
        if (index >= this->size()) {
            throw std::out_of_range("Splat index out of range");
        }
        return this->pin_read_chunk(index >> PAGE_SHIFT, ColHot).alpha()[index & PAGE_MASK];
    }

    void set_opacity(size_t index, float value) {
        if (index >= this->size()) {
            throw std::out_of_range("Splat index out of range");
        }
        this->pin_write_chunk(index >> PAGE_SHIFT, ColHot, false).alpha()[index & PAGE_MASK] = value;
    }

    // Lifecycle & residency tiering
    void demote_to_archive() { this->table_.set_tier_override(storage::ResidencyTier::Archive); }
    void restore_default_tiers() { this->table_.set_tier_override(std::nullopt); }
    uint64_t partition_identity(size_t partition_index = 0) const noexcept {
        return reinterpret_cast<uintptr_t>(this->table_.share_page_block(partition_index, 0).get());
    }

    template<typename Self>
    auto&& table(this Self&& self) noexcept {
        return std::forward_like<Self>(self.table_);
    }

    void limit_sh_degree(uint32_t maximum) {
        const uint32_t degree = std::min(this->sh_degree, maximum);
        if (degree == this->sh_degree) {
            return;
        }
        if (this->empty()) {
            this->sh_degree = degree;
            if (this->table_.partition_count() > 0) {
                this->table_ = storage::TieredTable(make_splat_schema(degree), 0, this->table_.cache());
            }
            return;
        }
        if (degree == 0) {
            // O(1) cold SH partition drop with zero touch on Partitions 0..2.
            this->table_.drop_tail_partitions(3);
            this->sh_degree = 0;
            return;
        }

        // 0 < degree < this->sh_degree: share Partitions 0..2 in O(pages), stream only truncated Partition 3.
        storage::TieredTable next(make_splat_schema(degree), this->size(), this->table_.cache());
        const size_t pages = this->page_count();
        for (size_t part = 0; part < 3; ++part) {
            for (size_t page = 0; page < pages; ++page) {
                next.set_shared_page_block(part, page, this->table_.share_page_block(part, page));
            }
        }
        const size_t old_sh = SH_COUNTS[this->sh_degree];
        const size_t new_sh = SH_COUNTS[degree];
        for (size_t page = 0; page < pages; ++page) {
            auto src = this->table_.pin_read_partition(3, page, storage::PinHint::Streaming);
            auto dst = next.pin_write_partition(3, page, true, storage::PinHint::Streaming);
            const float* src_ptr = src.tuples<float>().data();
            float* dst_ptr = dst.tuples<float>().data();
            const size_t rows = src.rows();
            for (size_t i = 0; i < rows; ++i) {
                std::copy_n(src_ptr + i * old_sh, new_sh, dst_ptr + i * new_sh);
            }
        }
        this->table_ = std::move(next);
        this->sh_degree = degree;
    }

    Splat select(std::span<const uint32_t> indices) const& {
        const auto profile = classify_selection_indices(indices, this->size());
        if (indices.empty()) {
            return Splat(0, this->sh_degree, this->table_.cache());
        }
        if (profile.is_identity) {
            Splat output;
            output.sh_degree = this->sh_degree;
            output.table_ = this->table_;
            output.restore_default_tiers();
            return output;
        }
        return select_out_of_core(*this, nullptr, indices, profile.non_decreasing);
    }

    Splat select(std::span<const uint32_t> indices) && {
        const auto profile = classify_selection_indices(indices, this->size());
        if (indices.empty()) {
            auto cache = this->table_.cache();
            const uint32_t degree = this->sh_degree;
            this->clear();
            return Splat(0, degree, std::move(cache));
        }
        if (profile.is_identity) {
            this->restore_default_tiers();
            this->block_offsets.clear();
            this->block_counts.clear();
            this->bounding_box = Eigen::AlignedBox3f();
            return std::move(*this);
        }
        if (profile.strictly_increasing) {
            // Strictly increasing implies indices[i] >= i for all i, so we can compact in-place
            // partition-by-partition preserving PageControlBlock identity with 1.0x peak memory.
            const size_t dst_pages = (indices.size() + PAGE_ROWS - 1) / PAGE_ROWS;
            const size_t part_count = this->table_.partition_count();
            for (size_t part = part_count; part-- > 0;) {
                const auto& plan = this->table_.layout().partitions[part];
                size_t cached_src_page = std::numeric_limits<size_t>::max();
                storage::PartitionReadLease src_lease;
                for (size_t dst_page = 0; dst_page < dst_pages; ++dst_page) {
                    const size_t dst_start = dst_page * PAGE_ROWS;
                    const size_t dst_rows = std::min(PAGE_ROWS, indices.size() - dst_start);
                    bool page_identity = true;
                    for (size_t i = 0; i < dst_rows; ++i) {
                        if (indices[dst_start + i] != dst_start + i) {
                            page_identity = false;
                            break;
                        }
                    }
                    if (page_identity) {
                        continue;
                    }
                    if (cached_src_page == dst_page) {
                        src_lease.reset();
                        cached_src_page = std::numeric_limits<size_t>::max();
                    }
                    auto dst_lease = this->table_.pin_write_partition(part, dst_page, false, storage::PinHint::Streaming);
                    for (size_t i = 0; i < dst_rows; ++i) {
                        const size_t dst_row = dst_start + i;
                        const size_t src_row = indices[dst_row];
                        if (src_row == dst_row) {
                            continue;
                        }
                        const size_t src_page = src_row >> PAGE_SHIFT;
                        const size_t src_local = src_row & PAGE_MASK;
                        if (src_page == dst_page) {
                            copy_partition_row_in_page(plan, dst_lease, src_local, i);
                        } else {
                            if (src_page != cached_src_page) {
                                src_lease.reset();
                                src_lease = this->table_.pin_read_partition(part, src_page, storage::PinHint::Streaming);
                                cached_src_page = src_page;
                            }
                            copy_partition_row(plan, src_lease, src_local, dst_lease, i);
                        }
                    }
                }
            }
            this->table_.resize(indices.size());
            this->block_offsets.clear();
            this->block_counts.clear();
            this->bounding_box = Eigen::AlignedBox3f();
            return std::move(*this);
        }

        return select_out_of_core(*this, this, indices, profile.non_decreasing);
    }

    void prepare_lod() {
        this->bounding_box = Eigen::AlignedBox3f();
        const float eps = std::numeric_limits<float>::epsilon();
        const size_t pages = this->page_count();
        if (pages == 0) {
            return;
        }

        auto valid_scale = [](float v) noexcept { return std::isfinite(v) && v > 0.0f; };

        auto process_page = [&](size_t page) -> Eigen::AlignedBox3f {
            bool invalid_alpha = false;
            bool invalid_scale = false;
            Eigen::AlignedBox3f page_box;
            {
                const auto chunk = this->pin_read_chunk(page, ColGeometry, storage::PinHint::Streaming);
                const size_t n = chunk.count();
                const auto xs = chunk.x();
                const auto ys = chunk.y();
                const auto zs = chunk.z();
                const auto alphas = chunk.alpha();
                const auto sxs = chunk.scale_x();
                const auto sys = chunk.scale_y();
                const auto szs = chunk.scale_z();
                const auto qxs = chunk.quat_x();
                const auto qys = chunk.quat_y();
                const auto qzs = chunk.quat_z();
                const auto qws = chunk.quat_w();
                for (size_t i = 0; i < n; ++i) {
                    if (!std::isfinite(alphas[i])) {
                        invalid_alpha = true;
                    }
                    const bool ok_x = valid_scale(sxs[i]);
                    const bool ok_y = valid_scale(sys[i]);
                    const bool ok_z = valid_scale(szs[i]);
                    if (!ok_x || !ok_y || !ok_z) {
                        invalid_scale = true;
                    }
                    const Eigen::Vector3f mean(xs[i], ys[i], zs[i]);
                    if (mean.allFinite()) {
                        const Eigen::Vector3f scale(ok_x ? sxs[i] : eps, ok_y ? sys[i] : eps, ok_z ? szs[i] : eps);
                        Eigen::Quaternionf rot;
                        rot.coeffs() = Eigen::Vector4f(qxs[i], qys[i], qzs[i], qws[i]);
                        page_box.extend(Gaussian::bounding_box(mean, scale, rot));
                    }
                }
            }
            if (invalid_alpha || invalid_scale) {
                const uint32_t write_mask = (invalid_alpha ? ColHot : ColNone) | (invalid_scale ? ColShape : ColNone);
                auto chunk = this->pin_write_chunk(page, write_mask, false, storage::PinHint::Streaming);
                const size_t n = chunk.count();
                if (invalid_alpha) {
                    auto alphas = chunk.alpha();
                    for (size_t i = 0; i < n; ++i) {
                        if (!std::isfinite(alphas[i])) {
                            alphas[i] = 0.0f;
                        }
                    }
                }
                if (invalid_scale) {
                    auto sxs = chunk.scale_x();
                    auto sys = chunk.scale_y();
                    auto szs = chunk.scale_z();
                    for (size_t i = 0; i < n; ++i) {
                        if (!valid_scale(sxs[i])) {
                            sxs[i] = eps;
                        }
                        if (!valid_scale(sys[i])) {
                            sys[i] = eps;
                        }
                        if (!valid_scale(szs[i])) {
                            szs[i] = eps;
                        }
                    }
                }
            }
            return page_box;
        };

        const auto cache = this->table_.cache() ? this->table_.cache() : storage::TieredCache::current();
        const auto& parts = this->table_.layout().partitions;
        const uint64_t geom_page_bytes =
            (!parts.empty() ? static_cast<uint64_t>(parts[0].page_byte_size) : 0ULL) +
            (parts.size() > 1 ? static_cast<uint64_t>(parts[1].page_byte_size) : 0ULL);
        const uint64_t per_worker_bytes = std::max<uint64_t>(1, 2ULL * geom_page_bytes);
        if (storage::bounded_page_workers(pages, per_worker_bytes, cache) <= 1) {
            for (size_t page = 0; page < pages; ++page) {
                this->bounding_box.extend(process_page(page));
            }
            return;
        }

        std::vector<Eigen::AlignedBox3f> page_boxes(pages);
        storage::parallel_pages(
            pages, per_worker_bytes,
            [&](size_t page) { page_boxes[page] = process_page(page); },
            cache
        );
        for (const auto& box : page_boxes) {
            this->bounding_box.extend(box);
        }
    }

    void compute_bounding_box() {
        this->bounding_box = Eigen::AlignedBox3f();
        const size_t pages = this->page_count();
        if (pages == 0) {
            return;
        }

        auto scan_page = [&](size_t page) -> Eigen::AlignedBox3f {
            Eigen::AlignedBox3f page_box;
            const auto chunk = this->pin_read_chunk(page, ColGeometry, storage::PinHint::Streaming);
            const size_t n = chunk.count();
            const auto xs = chunk.x();
            const auto ys = chunk.y();
            const auto zs = chunk.z();
            const auto sxs = chunk.scale_x();
            const auto sys = chunk.scale_y();
            const auto szs = chunk.scale_z();
            const auto qxs = chunk.quat_x();
            const auto qys = chunk.quat_y();
            const auto qzs = chunk.quat_z();
            const auto qws = chunk.quat_w();
            for (size_t i = 0; i < n; ++i) {
                Eigen::Quaternionf rot;
                rot.coeffs() = Eigen::Vector4f(qxs[i], qys[i], qzs[i], qws[i]);
                page_box.extend(
                    Gaussian::bounding_box(
                        Eigen::Vector3f(xs[i], ys[i], zs[i]), Eigen::Vector3f(sxs[i], sys[i], szs[i]), rot
                    )
                );
            }
            return page_box;
        };

        const auto cache = this->table_.cache() ? this->table_.cache() : storage::TieredCache::current();
        const auto& parts = this->table_.layout().partitions;
        const uint64_t geom_page_bytes =
            (!parts.empty() ? static_cast<uint64_t>(parts[0].page_byte_size) : 0ULL) +
            (parts.size() > 1 ? static_cast<uint64_t>(parts[1].page_byte_size) : 0ULL);
        const uint64_t per_worker_bytes = std::max<uint64_t>(1, 2ULL * geom_page_bytes);
        if (storage::bounded_page_workers(pages, per_worker_bytes, cache) <= 1) {
            for (size_t page = 0; page < pages; ++page) {
                this->bounding_box.extend(scan_page(page));
            }
            return;
        }

        std::vector<Eigen::AlignedBox3f> page_boxes(pages);
        storage::parallel_pages(
            pages, per_worker_bytes,
            [&](size_t page) { page_boxes[page] = scan_page(page); },
            cache
        );
        for (const auto& box : page_boxes) {
            this->bounding_box.extend(box);
        }
    }

    void compute_compact_bounding_box() {
        this->bounding_box = Eigen::AlignedBox3f();
        const size_t n = this->size();
        if (n == 0) {
            return;
        }
        const auto cache = this->table_.cache() ? this->table_.cache() : storage::TieredCache::current();
        storage::ScopedReservation ref_res;
        const uint64_t ref_bytes = static_cast<uint64_t>(n) * sizeof(std::pair<uint32_t, float>);
        if (cache && ref_bytes >= (uint64_t { 1 } << 20)) {
            ref_res = cache->budget().reserve_compute(ref_bytes);
        }

        auto area_metric = [](float sx, float sy, float sz) noexcept -> float {
            constexpr float P = 1.6075f;
            const float ax = std::abs(sx);
            const float ay = std::abs(sy);
            const float az = std::abs(sz);
            return std::pow(ax * ay, P) + std::pow(ax * az, P) + std::pow(ay * az, P);
        };

        auto ref = std::make_unique_for_overwrite<std::pair<uint32_t, float>[]>(n);
        const size_t pages = this->page_count();
        auto& pool = utility::threading::default_pool();
        const size_t max_page_w =
            pages <= 1 ? 1uz
                       : (pool.owns_current_thread() ? std::min(pages, 4uz)
                                                     : std::min(pages, pool.thread_count()));
        const auto& parts = this->table_.layout().partitions;
        const uint64_t shape_page_bytes = parts.size() > 1 ? static_cast<uint64_t>(parts[1].page_byte_size) : 0ULL;
        const uint64_t geom_page_bytes =
            (!parts.empty() ? static_cast<uint64_t>(parts[0].page_byte_size) : 0ULL) + shape_page_bytes;

        uint32_t pass1_workers = static_cast<uint32_t>(max_page_w);
        if (pass1_workers > 1 && cache) {
            pass1_workers =
                cache->budget().recommended_concurrency(std::max<uint64_t>(1, shape_page_bytes), pass1_workers);
        }
        utility::threading::parallel_chunks(
            pages,
            1,
            [&](size_t pb, size_t pe) {
                auto* ref_ptr = ref.get();
                for (size_t page = pb; page < pe; ++page) {
                    const auto chunk = this->pin_read_chunk(page, ColShape, storage::PinHint::Streaming);
                    const size_t start = chunk.start_row();
                    const size_t count = chunk.count();
                    const auto sxs = chunk.scale_x();
                    const auto sys = chunk.scale_y();
                    const auto szs = chunk.scale_z();
                    for (size_t i = 0; i < count; ++i) {
                        ref_ptr[start + i] = { static_cast<uint32_t>(start + i), area_metric(sxs[i], sys[i], szs[i]) };
                    }
                }
            },
            pass1_workers
        );

        size_t needed = static_cast<size_t>(static_cast<double>(n) * 0.95);
        if (needed == 0) {
            needed = n;
        }
        if (needed < n) {
            auto cmp_area = [](const std::pair<uint32_t, float>& a, const std::pair<uint32_t, float>& b) noexcept {
                const bool a_nan = std::isnan(a.second);
                const bool b_nan = std::isnan(b.second);
                if (a_nan != b_nan) {
                    return !a_nan;
                }
                if (a.second != b.second) {
                    return a.second < b.second;
                }
                return a.first < b.first;
            };
            const std::span ref_span(ref.get(), n);
            std::ranges::nth_element(ref_span, ref_span.begin() + static_cast<ptrdiff_t>(needed), cmp_area);
        }

        if (pages == 1) {
            const auto chunk = this->pin_read_chunk(0, ColGeometry, storage::PinHint::Streaming);
            const auto xs = chunk.x();
            const auto ys = chunk.y();
            const auto zs = chunk.z();
            const auto sxs = chunk.scale_x();
            const auto sys = chunk.scale_y();
            const auto szs = chunk.scale_z();
            const auto qxs = chunk.quat_x();
            const auto qys = chunk.quat_y();
            const auto qzs = chunk.quat_z();
            const auto qws = chunk.quat_w();
            const auto* ref_ptr = ref.get();
            for (size_t i = 0; i < needed; ++i) {
                const uint32_t idx = ref_ptr[i].first;
                Eigen::Quaternionf rot;
                rot.coeffs() = Eigen::Vector4f(qxs[idx], qys[idx], qzs[idx], qws[idx]);
                this->bounding_box.extend(
                    Gaussian::bounding_box(
                        Eigen::Vector3f(xs[idx], ys[idx], zs[idx]), Eigen::Vector3f(sxs[idx], sys[idx], szs[idx]), rot
                    )
                );
            }
            return;
        }

        // Multi-page: record kept rows in a compact bitset (N/8 bytes) and free `ref` before Pass 2
        // so Pass 2 streams ColGeometry pages sequentially with zero random page faults.
        std::vector<uint64_t> kept((n + 63) / 64, 0);
        {
            const auto* ref_ptr = ref.get();
            for (size_t i = 0; i < needed; ++i) {
                const uint32_t idx = ref_ptr[i].first;
                kept[idx >> 6] |= (uint64_t { 1 } << (idx & 63));
            }
        }
        ref.reset();
        ref_res.release();

        uint32_t pass2_workers = static_cast<uint32_t>(max_page_w);
        if (pass2_workers > 1 && cache) {
            pass2_workers =
                cache->budget().recommended_concurrency(std::max<uint64_t>(1, geom_page_bytes), pass2_workers);
        }

        auto scan_kept_page = [&](size_t page) -> Eigen::AlignedBox3f {
            Eigen::AlignedBox3f page_box;
            const auto chunk = this->pin_read_chunk(page, ColGeometry, storage::PinHint::Streaming);
            const size_t start = chunk.start_row();
            const size_t count = chunk.count();
            const auto xs = chunk.x();
            const auto ys = chunk.y();
            const auto zs = chunk.z();
            const auto sxs = chunk.scale_x();
            const auto sys = chunk.scale_y();
            const auto szs = chunk.scale_z();
            const auto qxs = chunk.quat_x();
            const auto qys = chunk.quat_y();
            const auto qzs = chunk.quat_z();
            const auto qws = chunk.quat_w();
            for (size_t i = 0; i < count; ++i) {
                const size_t global_idx = start + i;
                if ((kept[global_idx >> 6] & (uint64_t { 1 } << (global_idx & 63))) == 0) {
                    continue;
                }
                Eigen::Quaternionf rot;
                rot.coeffs() = Eigen::Vector4f(qxs[i], qys[i], qzs[i], qws[i]);
                page_box.extend(
                    Gaussian::bounding_box(
                        Eigen::Vector3f(xs[i], ys[i], zs[i]), Eigen::Vector3f(sxs[i], sys[i], szs[i]), rot
                    )
                );
            }
            return page_box;
        };

        if (pass2_workers <= 1) {
            for (size_t page = 0; page < pages; ++page) {
                this->bounding_box.extend(scan_kept_page(page));
            }
            return;
        }

        std::vector<Eigen::AlignedBox3f> page_boxes(pages);
        utility::threading::parallel_chunks(
            pages,
            1,
            [&](size_t pb, size_t pe) {
                for (size_t page = pb; page < pe; ++page) {
                    page_boxes[page] = scan_kept_page(page);
                }
            },
            pass2_workers
        );
        for (const auto& box : page_boxes) {
            this->bounding_box.extend(box);
        }
    }

private:
    static Splat select_out_of_core(
        const Splat& src,
        Splat* mutable_src,
        std::span<const uint32_t> indices,
        bool non_decreasing
    ) {
        Splat output(indices.size(), src.sh_degree, src.table().cache());
        const size_t src_pages = src.page_count();
        const size_t dst_pages = output.page_count();
        const size_t part_count = src.table().partition_count();
        const auto cache = src.table().cache() ? src.table().cache() : storage::TieredCache::current();

        // Process partitions in reverse order (ColSH -> ColColor -> ColShape -> ColHot):
        // 1. On rvalue select, heavy source partitions (ColdSH = 76% of data) are dropped immediately.
        // 2. ColHot finishes last so it stays warm in L1 for subsequent spatial operations.
        for (size_t part = part_count; part-- > 0;) {
            const auto& plan = src.table().layout().partitions[part];

            if (src_pages == 1) {
                auto src_lease = src.table().pin_read_partition(part, 0, storage::PinHint::Streaming);
                for (size_t dst_page = 0; dst_page < dst_pages; ++dst_page) {
                    const size_t dst_start = dst_page * Splat::PAGE_ROWS;
                    const size_t dst_rows = output.page_row_count(dst_page);
                    auto dst_lease = output.table().pin_write_partition(
                        part, dst_page, true, storage::PinHint::Streaming
                    );
                    if (plan.layout == storage::AccessPattern::ColumnarSoA) {
                        const size_t field_count = plan.fields.size();
                        for (size_t f = 0; f < field_count; ++f) {
                            const float* src_col = src_lease.column<float>(f).data();
                            float* dst_col = dst_lease.column<float>(f).data();
                            for (size_t i = 0; i < dst_rows; ++i) {
                                dst_col[i] = src_col[indices[dst_start + i]];
                            }
                        }
                    } else {
                        const size_t stride = plan.row_stride_bytes / sizeof(float);
                        const float* src_ptr = src_lease.tuples<float>().data();
                        float* dst_ptr = dst_lease.tuples<float>().data();
                        for (size_t i = 0; i < dst_rows; ++i) {
                            std::copy_n(
                                src_ptr + static_cast<size_t>(indices[dst_start + i]) * stride,
                                stride,
                                dst_ptr + i * stride
                            );
                        }
                    }
                }
            } else if (non_decreasing) {
                size_t cached_src_page = std::numeric_limits<size_t>::max();
                storage::PartitionReadLease src_lease;
                for (size_t dst_page = 0; dst_page < dst_pages; ++dst_page) {
                    const size_t dst_start = dst_page * Splat::PAGE_ROWS;
                    const size_t dst_rows = output.page_row_count(dst_page);
                    auto dst_lease = output.table().pin_write_partition(
                        part, dst_page, true, storage::PinHint::Streaming
                    );
                    for (size_t i = 0; i < dst_rows; ++i) {
                        const size_t src_row = indices[dst_start + i];
                        const size_t src_page = src_row >> Splat::PAGE_SHIFT;
                        const size_t src_local = src_row & Splat::PAGE_MASK;
                        if (src_page != cached_src_page) {
                            src_lease.reset();
                            src_lease = src.table().pin_read_partition(part, src_page, storage::PinHint::Streaming);
                            cached_src_page = src_page;
                        }
                        copy_partition_row(plan, src_lease, src_local, dst_lease, i);
                    }
                }
            } else {
                // Non-monotonic multi-page permutation (e.g., Morton order):
                // Window destination pages so pinned destination pages + concurrent source-page
                // workers fit cleanly inside L1 budget without evicting dirty destination pages
                // mid-window. Within each window, bucket rows by `src_page` (O(window_rows) counting
                // sort) so each source page is pinned and read at most once per window in parallel.
                const uint64_t page_bytes = static_cast<uint64_t>(std::max(1uz, plan.page_byte_size));
                const uint64_t bytes_per_win_page =
                    page_bytes + static_cast<uint64_t>(Splat::PAGE_ROWS) * sizeof(uint32_t);
                const bool is_unlimited = !cache || cache->budget().is_unlimited();
                const uint64_t limit = is_unlimited ? 0 : cache->budget().limit_bytes();
                const uint64_t reserved = is_unlimited ? 0 : cache->budget().reserved_bytes();
                const uint64_t available = (!is_unlimited && limit > reserved) ? (limit - reserved) : 0;
                const size_t dst_window_pages =
                    is_unlimited ? dst_pages
                                 : std::clamp(
                                       static_cast<size_t>(
                                           ((available / 5) * 3) / std::max<uint64_t>(bytes_per_win_page, 1)
                                       ),
                                       1uz,
                                       dst_pages
                                   );

                std::vector<size_t> counts(src_pages + 1, 0);
                std::vector<size_t> offsets(src_pages + 1, 0);
                std::vector<size_t> cursors(src_pages + 1, 0);
                std::vector<uint32_t> bucket_dst_rows;

                auto& pool = utility::threading::default_pool();
                const size_t max_pool_workers = std::min(src_pages, pool.thread_count());

                for (size_t dst_p_begin = 0; dst_p_begin < dst_pages; dst_p_begin += dst_window_pages) {
                    const size_t dst_p_end = std::min(dst_pages, dst_p_begin + dst_window_pages);
                    const size_t win_pages = dst_p_end - dst_p_begin;
                    const size_t row_begin = dst_p_begin * Splat::PAGE_ROWS;
                    const size_t row_end = std::min(indices.size(), dst_p_end * Splat::PAGE_ROWS);
                    const size_t window_rows = row_end - row_begin;

                    storage::ScopedReservation bucket_res;
                    const uint64_t scratch_bytes = static_cast<uint64_t>(window_rows) * sizeof(uint32_t);
                    if (cache && scratch_bytes >= (uint64_t { 1 } << 20)) {
                        bucket_res = cache->budget().reserve_compute(scratch_bytes);
                    }

                    std::ranges::fill(counts, 0uz);
                    for (size_t dst_row = row_begin; dst_row < row_end; ++dst_row) {
                        ++counts[static_cast<size_t>(indices[dst_row]) >> Splat::PAGE_SHIFT];
                    }
                    size_t running = 0;
                    for (size_t sp = 0; sp < src_pages; ++sp) {
                        offsets[sp] = running;
                        running += counts[sp];
                    }
                    offsets[src_pages] = running;

                    bucket_dst_rows.resize(window_rows);
                    std::ranges::copy(offsets, cursors.begin());
                    for (size_t dst_row = row_begin; dst_row < row_end; ++dst_row) {
                        const size_t sp = static_cast<size_t>(indices[dst_row]) >> Splat::PAGE_SHIFT;
                        bucket_dst_rows[cursors[sp]++] = static_cast<uint32_t>(dst_row);
                    }

                    // Keep every destination page in this window pinned for the entire scatter pass
                    // so active dirty destination pages can never be evicted & re-faulted mid-window.
                    std::vector<storage::PartitionWriteLease> dst_leases;
                    dst_leases.reserve(win_pages);
                    for (size_t dp = dst_p_begin; dp < dst_p_end; ++dp) {
                        dst_leases.push_back(
                            output.table().pin_write_partition(part, dp, true, storage::PinHint::Streaming)
                        );
                    }

                    // Bound concurrent source-page workers by remaining memory budget after pinned
                    // destination pages + bucket scratch so L1 stays strictly inside memoryLimit.
                    size_t workers = 1;
                    if (max_pool_workers > 1) {
                        if (is_unlimited) {
                            workers = max_pool_workers;
                        } else {
                            const uint64_t win_pinned_bytes = static_cast<uint64_t>(win_pages) * page_bytes;
                            const uint64_t cur_reserved = cache->budget().reserved_bytes();
                            const uint64_t budget_left =
                                limit > (cur_reserved + win_pinned_bytes) ? (limit - cur_reserved - win_pinned_bytes) : 0;
                            const uint64_t by_window_headroom = budget_left / std::max<uint64_t>(page_bytes * 2, 1);
                            const uint64_t by_recommended = cache->budget().recommended_concurrency(
                                page_bytes, static_cast<uint32_t>(max_pool_workers)
                            );
                            workers = static_cast<size_t>(std::clamp<uint64_t>(
                                std::min(by_window_headroom, by_recommended),
                                uint64_t { 1 },
                                static_cast<uint64_t>(max_pool_workers)
                            ));
                        }
                    }

                    const size_t stride = plan.row_stride_bytes / sizeof(float);
                    const size_t field_count = plan.fields.size();
                    auto scatter_src_page = [&](size_t sp) {
                        const size_t b_begin = offsets[sp];
                        const size_t b_end = offsets[sp + 1];
                        if (b_begin == b_end) {
                            return;
                        }
                        auto src_lease = src.table().pin_read_partition(part, sp, storage::PinHint::Streaming);
                        for (size_t k = b_begin; k < b_end;) {
                            const size_t dst_page = static_cast<size_t>(bucket_dst_rows[k]) >> Splat::PAGE_SHIFT;
                            auto& dst_lease = dst_leases[dst_page - dst_p_begin];
                            size_t k_end = k + 1;
                            while (k_end < b_end &&
                                   (static_cast<size_t>(bucket_dst_rows[k_end]) >> Splat::PAGE_SHIFT) == dst_page) {
                                ++k_end;
                            }
                            if (plan.layout == storage::AccessPattern::ColumnarSoA) {
                                for (size_t f = 0; f < field_count; ++f) {
                                    const float* src_col = src_lease.column<float>(f).data();
                                    float* dst_col = dst_lease.column<float>(f).data();
                                    for (size_t j = k; j < k_end; ++j) {
                                        const size_t dst_row = bucket_dst_rows[j];
                                        const size_t src_local = static_cast<size_t>(indices[dst_row]) & Splat::PAGE_MASK;
                                        dst_col[dst_row & Splat::PAGE_MASK] = src_col[src_local];
                                    }
                                }
                            } else {
                                const float* src_ptr = src_lease.tuples<float>().data();
                                float* dst_ptr = dst_lease.tuples<float>().data();
                                for (size_t j = k; j < k_end; ++j) {
                                    const size_t dst_row = bucket_dst_rows[j];
                                    const size_t src_local = static_cast<size_t>(indices[dst_row]) & Splat::PAGE_MASK;
                                    std::copy_n(
                                        src_ptr + src_local * stride,
                                        stride,
                                        dst_ptr + (dst_row & Splat::PAGE_MASK) * stride
                                    );
                                }
                            }
                            k = k_end;
                        }
                    };

                    utility::threading::parallel_chunks(
                        src_pages,
                        1,
                        [&](size_t begin, size_t end) {
                            for (size_t sp = begin; sp < end; ++sp) {
                                scatter_src_page(sp);
                            }
                        },
                        workers
                    );
                }
            }

            if (mutable_src != nullptr) {
                if (part > 0) {
                    mutable_src->table().drop_tail_partitions(part);
                } else {
                    mutable_src->clear();
                }
            }
        }

        return output;
    }

    storage::TieredTable table_;
};

} // namespace splat_transform::splat
