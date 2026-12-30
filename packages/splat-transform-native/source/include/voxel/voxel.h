#pragma once
#include <gpu/context.h>
#include <splat/splat.h>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

namespace splat_transform::voxel {
using BackendType = ComputeBackend;
enum class Compression {
    None,
    Gzip,
    Zstd,
};
enum class NodeEncoding {
    Raw,
    Compact,
};
enum class CollisionMesh {
    None,
    Faces,
    Smooth,
};

struct DenseBoxOptions {
    float minimum_axis_inflation = 1.5f;
    float minimum_volume_inflation = 4;
    float target_center_keep_ratio = 0.98f;
    float minimum_center_keep_ratio = 0.95f;
};
struct FilterClusterOptions {
    float voxel_resolution = 1;
    float opacity_cutoff = 0.999f;
    float min_contribution = 0.1f;
    std::optional<Eigen::Vector3f> seed;
};
struct Navigation {
    bool floor_fill = false;
    float floor_dilation = 0;
    float exterior_radius = 0;
    float capsule_height = 0;
    float capsule_radius = 0;
    std::optional<Eigen::Vector3f> seed;
};
struct Options {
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

struct GridSpec {
    float voxel_resolution;
    float opacity_cutoff;
    bool operator==(const GridSpec&) const = default;
};
class Grid;

struct Occupancy {
    Occupancy();
    Occupancy(Grid grid, Eigen::AlignedBox3f bounds, GridSpec spec);
    ~Occupancy();
    Occupancy(Occupancy&&) noexcept;
    Occupancy& operator=(Occupancy&&) noexcept;
    Occupancy(const Occupancy&) = delete;
    Occupancy& operator=(const Occupancy&) = delete;

    const Grid& grid() const noexcept { return *this->grid_; }
    Grid& grid() noexcept { return *this->grid_; }
    Eigen::AlignedBox3f bounds;
    GridSpec spec {};

private:
    std::unique_ptr<Grid> grid_;
};

using splat_transform::requires_gpu;
Occupancy generate_occupancy(
    const splat::Splat& data, GridSpec spec, BackendType backend = BackendType::Gpu
);
std::vector<uint32_t> filter_indices(
    const splat::Splat& data, const Occupancy& occupancy, float min_contribution, bool cluster
);
void write(
    const splat::Splat& data, const std::filesystem::path& directory, const Options& options = {},
    const std::function<void(Occupancy&&)>& cache_grid = {}
);
} // namespace splat_transform::voxel
