export module splat_transform.voxel.grid;

import std;
import splat_transform.third_party.eigen;
import splat_transform.utility;
import splat_transform.gpu.backend;
import splat_transform.voxel.brick_map;

namespace splat_transform::voxel {
export using BackendType = ComputeBackend;
export using splat_transform::requires_gpu;

export enum class Compression {
    None,
    Gzip,
    Zstd,
};
export enum class NodeEncoding {
    Raw,
    Compact,
};
export enum class CollisionMesh {
    None,
    Faces,
    Smooth,
};

export struct DenseBoxOptions {
    float minimum_axis_inflation = 1.5f;
    float minimum_volume_inflation = 4;
    float target_center_keep_ratio = 0.98f;
    float minimum_center_keep_ratio = 0.95f;
};
export struct FilterClusterOptions {
    float voxel_resolution = 1;
    float opacity_cutoff = 0.999f;
    float min_contribution = 0.1f;
    std::optional<Eigen::Vector3f> seed;
};
export struct Navigation {
    bool floor_fill = false;
    float floor_dilation = 0;
    float exterior_radius = 0;
    float capsule_height = 0;
    float capsule_radius = 0;
    std::optional<Eigen::Vector3f> seed;
};
export struct Options {
    BackendType backend = BackendType::Gpu;
    Compression compression = Compression::None;
    NodeEncoding node_encoding = NodeEncoding::Raw;
    CollisionMesh collision_mesh = CollisionMesh::None;
    float voxel_resolution = 0.05f;
    float opacity_cutoff = 0.1f;
    Eigen::AlignedBox3f box { Eigen::Vector3f::Constant(-100), Eigen::Vector3f::Constant(100) };
    // No value disables the corresponding optional processing phase.
    std::optional<DenseBoxOptions> auto_dense_box = DenseBoxOptions {};
    std::optional<FilterClusterOptions> filter_cluster = FilterClusterOptions {};
    Navigation navigation {};
};

export struct GridSpec {
    float voxel_resolution;
    float opacity_cutoff;
    bool operator==(const GridSpec&) const = default;
};

export inline constexpr std::array<int32_t, 3> BIT_STRIDES { 1, 4, 16 };
export constexpr uint64_t face_mask(int32_t axis, int32_t coordinate) {
    uint64_t result = 0;
    for (int32_t i = 0; i < 64; ++i) {
        if ((i / BIT_STRIDES[axis]) % 4 == coordinate) {
            result |= uint64_t { 1 } << i;
        }
    }
    return result;
}

export class Grid {
public:
    Eigen::Vector3i size = Eigen::Vector3i::Zero();
    Eigen::Vector3i blocks = Eigen::Vector3i::Zero();
    using Storage = BrickMap<16>;
    Storage masks;

    explicit Grid(Eigen::Vector3i dimensions = { 4, 4, 4 }) : size(dimensions) {
        for (size_t axis = 0; axis < 3; ++axis) {
            if (this->size[axis] <= 0 || this->size[axis] % 4) {
                throw std::runtime_error("Voxel grid dimensions must be positive multiples of four");
            }
            this->blocks[axis] = this->size[axis] / 4;
        }
        if (this->block_count() > 0x7fffffff) {
            throw std::runtime_error("Voxel grid exceeds the 31-bit block limit");
        }
        this->masks = Storage(this->blocks);
    }

    uint32_t block_index(Eigen::Vector3i p) const {
        return p[0] + p[1] * this->blocks[0] + static_cast<uint64_t>(p[2]) * this->blocks[0] * this->blocks[1];
    }

    Eigen::Vector3i block_point(uint32_t index) const {
        return { static_cast<int32_t>(index % this->blocks[0]),
            static_cast<int32_t>((index / this->blocks[0]) % this->blocks[1]),
            static_cast<int32_t>(index / (static_cast<uint64_t>(this->blocks[0]) * this->blocks[1])) };
    }

    uint64_t block_count() const {
        return static_cast<uint64_t>(this->blocks[0]) * this->blocks[1] * this->blocks[2];
    }

    bool contains(Eigen::Vector3i p) const { return (p.array() >= 0).all() && (p.array() < this->size.array()).all(); }
    uint64_t mask(uint32_t index) const { return this->masks.get(this->block_point(index)); }
    void set_mask(uint32_t index, uint64_t value) { this->masks.set(this->block_point(index), value); }

    void or_mask(Eigen::Vector3i block, uint64_t value) {
        if (value) {
            this->masks.set(block, this->masks.get(block) | value);
        }
    }

    bool get(Eigen::Vector3i p) const {
        return this->contains(p) &&
               ((this->masks.get(p / 4) >> ((p.x() & 3) + 4 * (p.y() & 3) + 16 * (p.z() & 3))) & 1);
    }

    void set(Eigen::Vector3i p) {
        if (this->contains(p)) {
            this->or_mask(p / 4, uint64_t { 1 } << ((p.x() & 3) + 4 * (p.y() & 3) + 16 * (p.z() & 3)));
        }
    }

    Grid inverted() const {
        Grid output = *this;
        output.masks.invert();
        return output;
    }

    Grid crop(Eigen::Vector3i minimum, Eigen::Vector3i maximum, bool invert = false) const {
        Grid output((maximum - minimum) * 4);
        if (invert != (this->masks.background() != 0)) {
            output.masks.invert();
        }
        this->masks.for_each_block(this->masks.background(), [&](Eigen::Vector3i p, uint64_t bits) {
            if ((p.array() >= minimum.array()).all() && (p.array() < maximum.array()).all()) {
                output.masks.set(p - minimum, invert ? ~bits : bits);
            }
        });
        return output;
    }

    std::optional<std::array<Eigen::Vector3i, 2>> extent(bool navigable = false) const {
        Eigen::Vector3i minimum = this->blocks, maximum { -1, -1, -1 };
        this->masks.for_each_block(navigable ? FULL_BLOCK : 0, [&](Eigen::Vector3i p, uint64_t) {
            minimum = minimum.cwiseMin(p);
            maximum = maximum.cwiseMax(p);
        });
        if (maximum.x() < 0) {
            return std::nullopt;
        }
        return std::array<Eigen::Vector3i, 2> { minimum, maximum };
    }

    uint64_t voxel_count() const { return this->masks.voxel_count(); }

    std::vector<uint32_t> active_blocks() const {
        std::vector<uint32_t> output;
        output.reserve(this->masks.occupied_blocks());
        this->masks.for_each_block(0, [&](Eigen::Vector3i p, uint64_t) { output.push_back(this->block_index(p)); });
        std::ranges::sort(output);
        return output;
    }
};

export inline constexpr int32_t BATCH_BLOCKS = Grid::Storage::BLOCK_SIDE;

export struct Occupancy {
    Occupancy() = default;
    Occupancy(Grid grid, Eigen::AlignedBox3f bounds, GridSpec spec)
        : bounds(bounds), spec(spec), grid_(std::move(grid)) {}
    ~Occupancy() = default;
    Occupancy(Occupancy&&) noexcept = default;
    Occupancy& operator=(Occupancy&&) noexcept = default;
    Occupancy(const Occupancy&) = delete;
    Occupancy& operator=(const Occupancy&) = delete;

    template<typename Self>
    auto&& grid(this Self&& self) noexcept {
        return std::forward_like<Self>(self.grid_);
    }

    Eigen::AlignedBox3f bounds;
    GridSpec spec {};

private:
    Grid grid_;
};

export struct Mesh {
    std::vector<float> positions;
    std::vector<uint32_t> indices;
};

export Grid unite(const Grid& left, const Grid& right) {
    Grid output(left.size);
    if (left.masks.background() || right.masks.background()) {
        output.masks.invert();
    }
    left.masks.for_each_block(left.masks.background(), [&](Eigen::Vector3i p, uint64_t bits) {
        output.masks.set(p, bits | right.masks.get(p));
    });
    right.masks.for_each_block(right.masks.background(), [&](Eigen::Vector3i p, uint64_t bits) {
        output.masks.set(p, bits | left.masks.get(p));
    });
    return output;
}

export Grid flood(const Grid& allowed, const std::vector<Eigen::Vector3i>& seeds, bool boundary = false) {
    Grid visited(allowed.size);
    std::deque<std::pair<uint32_t, uint64_t>> queue;
    auto enqueue = [&](Eigen::Vector3i p, uint64_t bits) {
        for (size_t a = 0; a < 3; ++a) {
            if (p[a] < 0 || p[a] >= allowed.blocks[a]) {
                return;
            }
        }
        const auto index = allowed.block_index(p);
        bits &= allowed.masks.get(p) & ~visited.masks.get(p);
        if (bits) {
            queue.emplace_back(index, bits);
        }
    };
    for (auto p : seeds) {
        if (allowed.contains(p)) {
            enqueue(
                { p[0] / 4, p[1] / 4, p[2] / 4 }, uint64_t { 1 } << ((p[0] & 3) + 4 * (p[1] & 3) + 16 * (p[2] & 3))
            );
        }
    }
    if (boundary) {
        for (int32_t axis = 0; axis < 3; ++axis) {
            const int32_t u = (axis + 1) % 3, v = (axis + 2) % 3;
            for (int32_t j = 0; j < allowed.blocks[v]; ++j) {
                for (int32_t i = 0; i < allowed.blocks[u]; ++i) {
                    Eigen::Vector3i p = Eigen::Vector3i::Zero();
                    p[u] = i;
                    p[v] = j;
                    enqueue(p, face_mask(axis, 0));
                    p[axis] = allowed.blocks[axis] - 1;
                    enqueue(p, face_mask(axis, 3));
                }
            }
        }
    }
    while (!queue.empty()) {
        auto [index, incoming] = queue.front();
        queue.pop_front();
        const auto p = allowed.block_point(index);
        const uint64_t old = visited.masks.get(p), permitted = allowed.masks.get(p);
        if (!(incoming & permitted & ~old)) {
            continue;
        }
        uint64_t reached = old | (incoming & permitted);
        while (true) {
            uint64_t expanded = reached;
            for (int32_t axis = 0; axis < 3; ++axis) {
                expanded |= (reached & ~face_mask(axis, 3)) << BIT_STRIDES[axis];
                expanded |= (reached & ~face_mask(axis, 0)) >> BIT_STRIDES[axis];
            }
            expanded &= permitted;
            if (expanded == reached) {
                break;
            }
            reached = expanded;
        }
        visited.masks.set(p, reached);
        const uint64_t added = reached & ~old;
        for (int32_t axis = 0; axis < 3; ++axis) {
            auto neighbor = p;
            neighbor[axis]--;
            enqueue(neighbor, (added & face_mask(axis, 0)) << (3 * BIT_STRIDES[axis]));
            neighbor[axis] += 2;
            enqueue(neighbor, (added & face_mask(axis, 3)) >> (3 * BIT_STRIDES[axis]));
        }
    }
    return visited;
}

export std::optional<Eigen::Vector3i> nearest_cell(const Grid& allowed, Eigen::Vector3i seed, int32_t radius) {
    if (allowed.get(seed)) {
        return seed;
    }
    for (int32_t r = 1; r <= radius; ++r) {
        for (int32_t z = -r; z <= r; ++z) {
            for (int32_t y = -r; y <= r; ++y) {
                for (int32_t x = -r; x <= r; ++x) {
                    if (std::abs(x) != r && std::abs(y) != r && std::abs(z) != r) {
                        continue;
                    }
                    Eigen::Vector3i p { seed[0] + x, seed[1] + y, seed[2] + z };
                    if (allowed.get(p)) {
                        return p;
                    }
                }
            }
        }
    }
    return std::nullopt;
}

export Grid filter_blocks(const Grid& grid) {
    constexpr std::array<uint64_t, 3> LOW_FACE { face_mask(0, 0), face_mask(1, 0), face_mask(2, 0) };
    constexpr std::array<uint64_t, 3> HIGH_FACE { face_mask(0, 3), face_mask(1, 3), face_mask(2, 3) };
    Grid output = grid;
    uint64_t removed = 0, filled = 0;
    grid.masks.for_each_block(0, [&](Eigen::Vector3i block, uint64_t bits) {
        if (bits == FULL_BLOCK) {
            return;
        }
        uint64_t any_neighbor = 0, all_neighbors = FULL_BLOCK;
        for (int32_t axis = 0; axis < 3; ++axis) {
            const int32_t stride = BIT_STRIDES[axis];
            // Shift all 64 cells at once, masking intra-block wraparound and
            // adding only the facing cells from the two neighboring blocks.
            uint64_t plus = (bits >> stride) & ~HIGH_FACE[axis];
            uint64_t minus = (bits << stride) & ~LOW_FACE[axis];
            auto adjacent = block;
            if (block[axis] + 1 < grid.blocks[axis]) {
                ++adjacent[axis];
                plus |= (grid.masks.get(adjacent) & LOW_FACE[axis]) << (3 * stride);
            }
            if (block[axis] > 0) {
                adjacent = block;
                --adjacent[axis];
                minus |= (grid.masks.get(adjacent) & HIGH_FACE[axis]) >> (3 * stride);
            }
            any_neighbor |= plus | minus;
            all_neighbors &= plus & minus;
        }
        const uint64_t filtered = (bits & any_neighbor) | all_neighbors;
        output.masks.set(block, filtered);
        removed += std::popcount(bits & ~filtered);
        filled += std::popcount(filtered & ~bits);
    });
    utility::logger().info("voxel filter: ", removed, " voxels removed, ", filled, " voxels filled");
    return output;
}

export void crop_grid(Grid& grid, Eigen::AlignedBox3f& bounds, float resolution, bool navigable, int32_t margin) {
    auto extent = grid.extent(navigable);
    if (!extent) {
        return;
    }
    auto [minimum, maximum] = *extent;
    for (int32_t axis = 0; axis < 3; ++axis) {
        minimum[axis] = std::max(0, minimum[axis] - margin);
        maximum[axis] = std::min(grid.blocks[axis], maximum[axis] + 1 + margin);
        bounds.max()[axis] = bounds.min()[axis] + maximum[axis] * 4 * resolution;
        bounds.min()[axis] += minimum[axis] * 4 * resolution;
    }
    grid = grid.crop(minimum, maximum);
}
} // namespace splat_transform::voxel
