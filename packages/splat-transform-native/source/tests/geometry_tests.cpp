#include "voxel/voxelize.h"
#include <io/json.h>
#include <spatial/sh_rotation.h>
#include <splat/splat_lod.h>
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <limits>
#include <utility>
#include <vector>

using namespace splat_transform;
namespace {
void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}
void center_bounds() {
    const auto empty = splat::bounds(splat::Splat());
    require(empty.min().isZero(0) && empty.max().isZero(0), "Empty center bounds must remain the origin");
    require(
        io::bounds_json(empty).dump() == "{\"min\":[0.0,0.0,0.0],\"max\":[0.0,0.0,0.0]}",
        "Bounds JSON changed its array schema"
    );
    constexpr std::array levels { splat::lod::SplatLevelParameters { 1.0f, 1.0f } };
    const auto lod = splat::lod::generate_blocked_lod({}, levels, 1, splat::block::SplitNormal::None);
    require(
        lod.blocks.size() == 1 && lod.blocks[0].bounds.min().isZero(0) && lod.blocks[0].bounds.max().isZero(0),
        "Empty LOD metadata must keep zero bounds"
    );
    splat::Splat data(5, 0);
    data.gaussians[0].mean = { -2, 3, 7 };
    data.gaussians[1].mean = { 4, -1, 5 };
    data.gaussians[2].mean = { 0, 2, -3 };
    data.gaussians[3].mean = { 100, 100, 100 };
    data.gaussians[4].mean = { -1, 1, 2 };
    const auto all = splat::bounds(data);
    require(
        all.min() == Eigen::Vector3f(-2, -1, -3) && all.max() == Eigen::Vector3f::Constant(100),
        "Center bounds lost an extremum"
    );
    const std::array<uint32_t, 3> indices { 4, 1, 4 };
    const auto subset = splat::bounds(data, indices);
    require(
        subset.min() == Eigen::Vector3f(-1, -1, 2) && subset.max() == Eigen::Vector3f(4, 1, 5),
        "Subset bounds include an unselected point"
    );
    const auto none = splat::bounds(data, {});
    require(none.min().isZero(0) && none.max().isZero(0), "Empty subset bounds must remain the origin");
    require(
        splat::dense_bounds(data, 1).min() == all.min() && splat::dense_bounds(data, 1).max() == all.max(),
        "Full-density bounds changed"
    );
    data.gaussians[3].mean.setConstant(std::numeric_limits<float>::quiet_NaN());
    const auto finite = splat::bounds(data);
    require(
        finite.min() == Eigen::Vector3f(-2, -1, -3) && finite.max() == Eigen::Vector3f(4, 3, 7),
        "NaN centers changed min/max accumulation"
    );
    data.gaussians[0].mean.x() = -std::numeric_limits<float>::infinity();
    data.gaussians[1].mean.x() = std::numeric_limits<float>::infinity();
    require(
        std::isinf(splat::bounds(data).min().x()) && std::isinf(splat::bounds(data).max().x()),
        "Infinite center bounds were narrowed"
    );
    require(
        splat::morton_order(data) == std::vector<uint32_t> { 0, 1, 2, 3, 4 },
        "Nonfinite Morton ranges must preserve input order"
    );
    splat::Splat ties(4, 0);
    ties.gaussians[0].mean.x() = 1;
    ties.gaussians[2].mean.x() = 1;
    require(splat::morton_order(ties) == std::vector<uint32_t> { 1, 3, 0, 2 }, "Morton ties lost stable input order");
}
void gaussian_bounds() {
    splat::Gaussian point;
    point.mean = { 5, -3, 2 };
    point.scale = { -1, 2, -3 };
    point.rotation.setIdentity();
    const auto identity = point.bounding_box();
    require(
        identity.min() == point.mean - Eigen::Vector3f(3, 6, 9) &&
            identity.max() == point.mean + Eigen::Vector3f(3, 6, 9),
        "Identity Gaussian bounds must use absolute scales and the default three-sigma extent"
    );

    const float pi = std::acos(-1.0f);
    point.rotation = Eigen::Quaternionf(Eigen::AngleAxisf(pi / 2, Eigen::Vector3f::UnitZ()));
    const auto quarter_turn = point.bounding_box();
    require(
        quarter_turn.min().isApprox(point.mean - Eigen::Vector3f(6, 3, 9), 1e-6f) &&
            quarter_turn.max().isApprox(point.mean + Eigen::Vector3f(6, 3, 9), 1e-6f),
        "Quarter-turn Gaussian bounds must swap the X and Y extents"
    );

    point.rotation = Eigen::Quaternionf(Eigen::AngleAxisf(pi / 4, Eigen::Vector3f::UnitZ()));
    const Eigen::Vector3f expected_extent(2 * std::sqrt(2.5f), 2 * std::sqrt(2.5f), 6);
    const auto oblique = point.bounding_box(2);
    require(
        oblique.min().isApprox(point.mean - expected_extent, 1e-6f) &&
            oblique.max().isApprox(point.mean + expected_extent, 1e-6f),
        "Oblique Gaussian bounds must tightly enclose the ellipsoid, not its rotated local box"
    );
    const auto zero = point.bounding_box(0);
    require(
        zero.min() == point.mean && zero.max() == point.mean, "Zero-sigma bounds must collapse to the Gaussian center"
    );

    point.scale.setConstant(2);
    point.rotation = Eigen::Quaternionf(Eigen::AngleAxisf(0.73f, Eigen::Vector3f(1, 2, 3).normalized()));
    const auto sphere = point.bounding_box();
    require(
        sphere.min().isApprox(point.mean - Eigen::Vector3f::Constant(6), 1e-6f) &&
            sphere.max().isApprox(point.mean + Eigen::Vector3f::Constant(6), 1e-6f),
        "Isotropic Gaussian bounds must not expand under rotation"
    );
}
void compact_block_bounds() {
    for (const auto normal : { splat::block::SplitNormal::None, splat::block::SplitNormal::Y }) {
        splat::Splat input(40, 0);
        for (size_t i = 0; i < input.size(); ++i) {
            auto& point = input.gaussians[i];
            point.mean = { i < 20 ? -20.0f : 20.0f, 0, 0 };
            point.scale = { 0.1f, 0.2f, 0.05f };
            point.rotation = Eigen::Quaternionf(Eigen::AngleAxisf(std::acos(-1.0f) / 4, Eigen::Vector3f::UnitZ()));
            point.opacity = 1;
        }
        // Each leaf keeps all twenty Gaussians, but its bounds exclude the largest one.
        input.gaussians[0].scale = { 2, 1, 0.5f };
        input.gaussians[20].scale = { 2, 1, 0.5f };
        input.prepare_lod();
        const auto blocks = splat::block::split(std::move(input), 0.5f, normal);
        require(blocks.size() == 2, "Separated Gaussian clusters must form two blocks");
        for (const auto& block : blocks) {
            require(block.size() == 20, "Block splitting changed the cluster membership");
            const auto& center = block.gaussians.front().mean;
            const Eigen::Vector3f expected_extent(3 * std::sqrt(0.025f), 3 * std::sqrt(0.025f), 0.15f);
            require(
                block.bounding_box.min().isApprox(center - expected_extent, 1e-6f) &&
                    block.bounding_box.max().isApprox(center + expected_extent, 1e-6f),
                "Compact block bounds must use the rotated extents of the retained ninety-five percent"
            );
            size_t outside = 0;
            for (const auto& point : block.gaussians) {
                outside += !block.bounding_box.contains(point.bounding_box());
            }
            require(outside == 1, "The largest Gaussian must remain in the block without expanding its compact bounds");
        }
    }
}
void voxel_geometry() {
    splat::Gaussian point;
    point.scale = { 1, 2, 3 };
    point.opacity = 1;
    point.rotation.setIdentity();
    require(voxel::extents(point) == Eigen::Vector3f(3, 6, 9), "Identity voxel extents changed");
    point.rotation =
        Eigen::Quaternionf(Eigen::AngleAxisf(static_cast<float>(std::acos(-1.0) / 2), Eigen::Vector3f::UnitZ()));
    require(voxel::extents(point).isApprox(Eigen::Vector3f(6, 3, 9), 1e-6f), "Voxel extents lost the rotation");
    point.opacity = voxel::ALPHA_THRESHOLD;
    point.scale.x() = std::numeric_limits<float>::infinity();
    require(voxel::extents(point).isZero(0), "Opacity threshold must precede extent arithmetic");
    splat::Splat invalid(1, 0);
    invalid.gaussians[0] = point;
    invalid.gaussians[0].opacity = 1;
    const auto prepared = voxel::prepare(invalid);
    require(
        prepared.invalid_extents.size() == 1 && prepared.scene.isEmpty(),
        "Invalid voxel extents changed the scene bounds"
    );
    require(
        prepared.gaussians[0].values[11] == 0 && prepared.gaussians[0].values[12] == 0 &&
            prepared.gaussians[0].values[13] == 0,
        "Invalid extents must be packed as zero"
    );

    voxel::Gaussian packed;
    packed.values[4] = point.rotation.w();
    packed.values[5] = point.rotation.x();
    packed.values[6] = point.rotation.y();
    packed.values[7] = point.rotation.z();
    packed.values[8] = 1;
    packed.values[9] = 2;
    packed.values[10] = 3;
    require(
        std::abs(voxel::distance_squared(packed, { 4, 3, 6 }) - 17) < 1e-5f,
        "Packed wxyz rotation changed the Gaussian distance"
    );
    packed.values[4] = packed.values[5] = packed.values[6] = packed.values[7] = 0;
    require(
        std::abs(voxel::distance_squared(packed, { 1, 2, 3 }) - 3) < 1e-6f,
        "Zero quaternion distance convention changed"
    );
    packed.values[8] = -1;
    packed.values[9] = 0;
    packed.values[10] = 1e-10f;
    require(
        std::abs(voxel::distance_squared(packed, Eigen::Vector3f::Constant(1e-8f)) - 3) < 1e-6f,
        "Distance scale floor changed"
    );
    packed.values[8] = std::numeric_limits<float>::quiet_NaN();
    require(
        std::isnan(voxel::distance_squared(packed, Eigen::Vector3f::Ones())),
        "Distance no longer propagates a NaN scale"
    );
}
void voxel_selection() {
    for (uint32_t degree = 0; degree <= 3; ++degree) {
        splat::Splat source(12, degree);
        for (size_t i = 0; i < source.size(); ++i) {
            auto& point = source.gaussians[i];
            point.mean = { static_cast<float>(i), static_cast<float>(i % 3), -static_cast<float>(i) };
            point.scale = { 0.1f, 0.2f, 0.3f };
            point.rotation.setIdentity();
            point.opacity = 0.8f;
            for (size_t j = 0; j < point.sh.size(); ++j) {
                point.sh[j] = static_cast<float>(i * 100 + j);
            }
        }
        for (const auto i : { 0, 3, 5, 7, 11 }) {
            source.gaussians[i].scale.x() = std::numeric_limits<float>::infinity();
        }
        source.gaussians[10].opacity = voxel::ALPHA_THRESHOLD;
        const auto original = source;
        for (const std::vector<uint32_t> indices :
            { std::vector<uint32_t> {}, { 0, 3, 5, 7, 11 }, { 1, 2, 4, 6, 8, 9, 10 }, { 0, 2, 3, 4, 7, 10, 11 } }) {
            auto actual = voxel::prepare(source);
            const auto* allocation = actual.gaussians.data();
            const auto expected = voxel::prepare(source.select(indices));
            actual.select(indices);
            require(actual.gaussians.data() == allocation, "Voxel selection must reuse its geometry allocation");
            require(
                actual.gaussians.size() == expected.gaussians.size() &&
                    actual.invalid_extents == expected.invalid_extents,
                "Voxel selection lost indices or invalid-extent accounting"
            );
            require(
                actual.scene.min() == expected.scene.min() && actual.scene.max() == expected.scene.max(),
                "Voxel selection changed scene bounds"
            );
            for (size_t i = 0; i < actual.gaussians.size(); ++i) {
                require(
                    actual.gaussians[i].values == expected.gaussians[i].values,
                    "Voxel selection changed packed geometry or input order"
                );
            }
            // Repeated compaction must also remap the sparse invalid indices.
            if (actual.gaussians.size() > 2) {
                const std::array<uint32_t, 2> subset { 1, 2 };
                actual.select(subset);
                const auto twice = voxel::prepare(source.select(indices).select(subset));
                require(
                    actual.invalid_extents == twice.invalid_extents && actual.scene.min() == twice.scene.min() &&
                        actual.scene.max() == twice.scene.max(),
                    "Repeated voxel selection changed invalid-extent bounds"
                );
            }
        }
        for (size_t i = 0; i < source.size(); ++i) {
            require(
                source.gaussians[i].mean == original.gaussians[i].mean, "Voxel selection mutated shared input positions"
            );
            for (size_t j = 0; j < source.gaussians[i].sh.size(); ++j) {
                require(
                    source.gaussians[i].sh[j] == original.gaussians[i].sh[j],
                    "Voxel selection mutated shared SH coefficients"
                );
            }
        }
    }
}
void sh_rotation() {
    const Eigen::Matrix3f rotation = Eigen::AngleAxisf(0.73f, Eigen::Vector3f(1, 2, 3).normalized()).toRotationMatrix();
    const spatial::ShRotation forward(rotation), backward(rotation.transpose()), identity(Eigen::Matrix3f::Identity());
    for (uint32_t degree = 0; degree <= splat::MAX_SH_DEGREE; ++degree) {
        splat::ShCoefficients original(3 + splat::SH_COUNTS[degree]);
        for (size_t i = 0; i < original.size(); ++i) {
            original[i] = static_cast<float>(std::sin(static_cast<double>(i) * 0.73)) * 0.3f;
        }
        auto actual = original;
        identity.apply(actual);
        for (size_t i = 0; i < actual.size(); ++i) {
            require(std::abs(actual[i] - original[i]) < 2e-6f, "Identity SH rotation changed a coefficient");
        }
        forward.apply(actual);
        for (size_t c = 0; c < 3; ++c) {
            require(actual[c] == original[c], "SH rotation changed the DC channels");
            for (uint32_t band = 1; band <= degree; ++band) {
                double before = 0, after = 0;
                for (uint32_t i = band * band; i < (band + 1) * (band + 1); ++i) {
                    before += static_cast<double>(original[i * 3 + c]) * original[i * 3 + c];
                    after += static_cast<double>(actual[i * 3 + c]) * actual[i * 3 + c];
                }
                require(std::abs(before - after) < 2e-5 * (1 + before), "SH rotation changed band energy or RGB order");
            }
        }
        backward.apply(actual);
        for (size_t i = 0; i < actual.size(); ++i) {
            require(std::abs(actual[i] - original[i]) < 2e-5f, "In-place SH inverse rotation lost coefficients");
        }
    }
    // A rotated zonal harmonic has coefficients Y_4m(direction) / Y_40(UnitZ) in the gsplat basis.
    const Eigen::Vector3f direction = Eigen::Vector3f(2, -3, 6) / 7;
    const auto zonal_rotation = Eigen::Quaternionf::FromTwoVectors(Eigen::Vector3f::UnitZ(), direction);
    splat::ShCoefficients zonal(75);
    zonal[(16 + 4) * 3] = 1;
    spatial::ShRotation(zonal_rotation.toRotationMatrix()).apply(zonal);
    constexpr std::array<float, 9> expected { 0.036960099f, 0.047042525f, -0.567165930f, 0.622314117f,
        -0.018586006f, -0.414876078f, -0.236319138f, 0.240439575f, -0.036652098f };
    for (size_t m = 0; m < expected.size(); ++m) {
        require(std::abs(zonal[(16 + m) * 3] - expected[m]) < 2e-5f, "SH4 rotation changed basis or signs");
    }
}
float area(const voxel::Mesh& mesh) {
    float result = 0;
    for (size_t i = 0; i < mesh.indices.size(); i += 3) {
        const Eigen::Map<const Eigen::Vector3f> a(mesh.positions.data() + mesh.indices[i] * 3);
        const Eigen::Map<const Eigen::Vector3f> b(mesh.positions.data() + mesh.indices[i + 1] * 3);
        const Eigen::Map<const Eigen::Vector3f> c(mesh.positions.data() + mesh.indices[i + 2] * 3);
        result += (b - a).cross(c - a).norm() * 0.5f;
    }
    return result;
}
void coplanar_mesh() {
    voxel::Mesh mesh { { 0, 0, 0, -1, -1, 0, 1, -1, 0, 1, 1, 0, -1, 1, 0 }, { 0, 1, 2, 0, 2, 3, 0, 3, 4, 0, 4, 1 } };
    for (const bool tilted : { false, true }) {
        if (tilted) {
            const Eigen::Quaternionf rotation(Eigen::AngleAxisf(0.49f, Eigen::Vector3f(2, 3, 1).normalized()));
            for (size_t i = 0; i < mesh.positions.size(); i += 3) {
                Eigen::Map<Eigen::Vector3f> point(mesh.positions.data() + i);
                point = rotation * point + Eigen::Vector3f(3, -2, 1);
            }
        }
        const auto simplified = voxel::merge_coplanar(mesh, 0.05f);
        require(
            simplified.positions.size() == 12 && simplified.indices.size() == 6,
            "Coplanar merge did not remove the interior vertex"
        );
        require(std::abs(area(simplified) - area(mesh)) < 1e-5f, "Coplanar merge changed the projected polygon");
    }
}
void verify_voxel_faces(const voxel::Grid& grid, const Eigen::AlignedBox3f& bounds, float resolution) {
    const auto mesh = voxel::voxel_faces(grid, bounds, resolution);
    const auto repeat = voxel::voxel_faces(grid, bounds, resolution);
    require(
        mesh.positions == repeat.positions && mesh.indices == repeat.indices,
        "Voxel face mesh output is not deterministic"
    );
    const uint64_t voxels = grid.voxel_count();
    if (voxels == 0) {
        require(mesh.positions.empty() && mesh.indices.empty(), "Empty voxel grid must produce an empty face mesh");
        return;
    }
    require(
        mesh.positions.size() % 3 == 0 && mesh.indices.size() % 3 == 0 && !mesh.indices.empty(),
        "Voxel face mesh produced malformed vertex or index buffers"
    );
    uint64_t exposed_faces = 0;
    for (const auto index : grid.active_blocks()) {
        const auto block = grid.block_point(index);
        auto bits = grid.mask(index);
        while (bits) {
            const int32_t bit = std::countr_zero(bits);
            bits &= bits - 1;
            const Eigen::Vector3i p { block[0] * 4 + bit % 4, block[1] * 4 + bit / 4 % 4, block[2] * 4 + bit / 16 };
            for (int32_t axis = 0; axis < 3; ++axis) {
                for (int32_t side = 0; side < 2; ++side) {
                    auto neighbor = p;
                    neighbor[axis] += side ? 1 : -1;
                    if (!grid.get(neighbor)) {
                        ++exposed_faces;
                    }
                }
            }
        }
    }
    const size_t vertex_count = mesh.positions.size() / 3;
    std::vector<std::array<float, 3>> sorted_positions(vertex_count);
    for (size_t i = 0; i < vertex_count; ++i) {
        sorted_positions[i] = { mesh.positions[i * 3], mesh.positions[i * 3 + 1], mesh.positions[i * 3 + 2] };
    }
    std::sort(sorted_positions.begin(), sorted_positions.end());
    require(
        std::adjacent_find(sorted_positions.begin(), sorted_positions.end()) == sorted_positions.end(),
        "Voxel face mesh emitted duplicate vertices"
    );
    double total_area = 0;
    double signed_volume = 0;
    std::vector<std::pair<uint32_t, uint32_t>> forward_edges;
    std::vector<std::pair<uint32_t, uint32_t>> reverse_edges;
    forward_edges.reserve(mesh.indices.size());
    reverse_edges.reserve(mesh.indices.size());
    for (size_t i = 0; i < mesh.indices.size(); i += 3) {
        const uint32_t i0 = mesh.indices[i];
        const uint32_t i1 = mesh.indices[i + 1];
        const uint32_t i2 = mesh.indices[i + 2];
        require(
            i0 < vertex_count && i1 < vertex_count && i2 < vertex_count && i0 != i1 && i1 != i2 && i2 != i0,
            "Voxel face mesh emitted an out-of-range or degenerate triangle index"
        );
        const Eigen::Vector3d a(mesh.positions[i0 * 3], mesh.positions[i0 * 3 + 1], mesh.positions[i0 * 3 + 2]);
        const Eigen::Vector3d b(mesh.positions[i1 * 3], mesh.positions[i1 * 3 + 1], mesh.positions[i1 * 3 + 2]);
        const Eigen::Vector3d c(mesh.positions[i2 * 3], mesh.positions[i2 * 3 + 1], mesh.positions[i2 * 3 + 2]);
        const double triangle_area = (b - a).cross(c - a).norm() * 0.5;
        require(triangle_area > 0, "Voxel face mesh emitted a zero-area triangle");
        total_area += triangle_area;
        signed_volume += a.dot(b.cross(c)) / 6.0;
        forward_edges.emplace_back(i0, i1);
        forward_edges.emplace_back(i1, i2);
        forward_edges.emplace_back(i2, i0);
        reverse_edges.emplace_back(i1, i0);
        reverse_edges.emplace_back(i2, i1);
        reverse_edges.emplace_back(i0, i2);
    }
    std::sort(forward_edges.begin(), forward_edges.end());
    std::sort(reverse_edges.begin(), reverse_edges.end());
    require(
        forward_edges == reverse_edges,
        "Voxel face mesh has open boundaries, T-junctions, or inconsistent triangle winding"
    );
    const double expected_area = static_cast<double>(exposed_faces) * resolution * resolution;
    const double expected_volume = static_cast<double>(voxels) * resolution * resolution * resolution;
    require(
        std::abs(total_area - expected_area) < 1e-3 * (1 + expected_area),
        "Voxel face mesh surface area does not match exposed voxel faces"
    );
    require(
        std::abs(signed_volume - expected_volume) < 1e-3 * (1 + std::abs(expected_volume)),
        "Voxel face mesh signed volume does not match occupied voxel volume"
    );
}
void voxel_faces_mesh() {
    const Eigen::AlignedBox3f origin(Eigen::Vector3f(-2.0f, 1.5f, -0.5f), Eigen::Vector3f(2.0f, 5.5f, 3.5f));
    verify_voxel_faces(voxel::Grid({ 4, 4, 4 }), origin, 0.25f);

    // Concave geometry, holes, overhangs, diagonal touches, and T-junctions.
    voxel::Grid concave({ 16, 16, 16 });
    uint32_t state = 0x12345678u;
    for (int32_t z = 1; z < 15; ++z) {
        for (int32_t y = 1; y < 15; ++y) {
            for (int32_t x = 1; x < 15; ++x) {
                state = state * 1664525u + 1013904223u;
                if ((state >> 24) < 140) {
                    concave.set({ x, y, z });
                }
            }
        }
    }
    verify_voxel_faces(concave, origin, 0.25f);

    // Multi-word 2D bitset spans crossing 64-bit word boundaries.
    voxel::Grid tall({ 16, 16, 140 });
    for (int32_t z = 0; z < 135; ++z) {
        for (int32_t x = 2; x <= 10; ++x) {
            if (x == 4 && (z == 127 || z == 128)) {
                continue;
            }
            tall.set({ x, 4, z });
        }
        tall.set({ 0, 0, z });
    }
    for (int32_t z = 0; z < 64; ++z) {
        for (int32_t x = 2; x <= 6; ++x) {
            tall.set({ x, 5, z });
        }
    }
    for (int32_t z = 63; z <= 65; ++z) {
        for (int32_t x = 7; x <= 9; ++x) {
            tall.set({ x, 5, z });
        }
    }
    verify_voxel_faces(tall, origin, 0.5f);
    require(
        voxel::voxel_faces(tall, origin, 0.5f).indices.size() / 3 < 200,
        "Greedy voxel face merging did not collapse multi-word spans"
    );

    // Sparse plane fallback: wide bounding box with a complex concave patch and a distant strip.
    voxel::Grid sparse_plane({ 504, 4, 504 });
    for (int32_t z = 0; z < 12; ++z) {
        for (int32_t x = 0; x < 12; ++x) {
            state = state * 1664525u + 1013904223u;
            if ((state >> 24) < 160) {
                sparse_plane.set({ x, 0, z });
            }
        }
    }
    sparse_plane.set({ 500, 0, 500 });
    sparse_plane.set({ 501, 0, 500 });
    verify_voxel_faces(sparse_plane, origin, 1.0f);

    // Sparse plane-span fallback: plane span exceeds counting-sort threshold.
    voxel::Grid sparse_span({ 4200, 4, 4 });
    for (const Eigen::Vector3i cell :
        { Eigen::Vector3i { 0, 0, 0 }, { 1, 0, 0 }, { 1, 1, 0 }, { 4198, 0, 0 }, { 4199, 0, 0 }, { 4199, 1, 0 } }) {
        sparse_span.set(cell);
    }
    verify_voxel_faces(sparse_span, origin, 1.0f);
}
void verify_marching_cubes(const voxel::Grid& grid, const Eigen::AlignedBox3f& bounds, float resolution) {
    const auto mesh = voxel::marching_cubes(grid, bounds, resolution);
    const auto repeat = voxel::marching_cubes(grid, bounds, resolution);
    require(
        mesh.positions == repeat.positions && mesh.indices == repeat.indices,
        "Marching cubes mesh output is not deterministic"
    );
    if (grid.voxel_count() == 0) {
        require(mesh.positions.empty() && mesh.indices.empty(), "Empty voxel grid must produce an empty smooth mesh");
        return;
    }
    require(
        mesh.positions.size() % 3 == 0 && mesh.indices.size() % 3 == 0 && !mesh.indices.empty(),
        "Marching cubes produced malformed vertex or index buffers"
    );
    const size_t vertex_count = mesh.positions.size() / 3;
    std::vector<std::array<int32_t, 3>> quantized(vertex_count);
    for (size_t i = 0; i < vertex_count; ++i) {
        for (int32_t a = 0; a < 3; ++a) {
            const float coord = (mesh.positions[i * 3 + a] - bounds.min()[a]) / (resolution * 0.5f);
            quantized[i][a] = static_cast<int32_t>(std::lround(coord));
        }
    }
    std::sort(quantized.begin(), quantized.end());
    require(
        std::adjacent_find(quantized.begin(), quantized.end()) == quantized.end(),
        "Marching cubes emitted duplicate vertices across slices or edges"
    );
    std::vector<uint64_t> forward_edges, reverse_edges;
    forward_edges.reserve(mesh.indices.size());
    reverse_edges.reserve(mesh.indices.size());
    for (size_t i = 0; i < mesh.indices.size(); i += 3) {
        const std::array<uint32_t, 3> tri { mesh.indices[i], mesh.indices[i + 1], mesh.indices[i + 2] };
        for (const uint32_t v : tri) {
            require(v < vertex_count, "Marching cubes triangle references an out-of-range vertex");
        }
        for (size_t e = 0; e < 3; ++e) {
            const uint64_t u = tri[e];
            const uint64_t v = tri[(e + 1) % 3];
            forward_edges.push_back((u << 32) | v);
            reverse_edges.push_back((v << 32) | u);
        }
    }
    std::sort(forward_edges.begin(), forward_edges.end());
    std::sort(reverse_edges.begin(), reverse_edges.end());
    require(
        forward_edges == reverse_edges, "Marching cubes mesh has open boundaries or inconsistent winding across slices"
    );
    const auto merged = voxel::merge_coplanar(mesh, resolution);
    require(!merged.indices.empty(), "Coplanar merge emptied a non-empty marching cubes mesh");
    const float raw_area = area(mesh);
    require(
        std::abs(area(merged) - raw_area) < 1e-3f * (1.0f + raw_area),
        "Coplanar merge changed marching cubes surface area"
    );
}
void marching_cubes_mesh() {
    const Eigen::AlignedBox3f origin(Eigen::Vector3f(-1.5f, 0.5f, -2.0f), Eigen::Vector3f(4.5f, 6.5f, 4.0f));
    verify_marching_cubes(voxel::Grid({ 4, 4, 4 }), origin, 0.25f);

    // Adjacent Z-slices crossing bz = 0 -> 1 -> 2 boundaries (z = 4 and z = 8).
    voxel::Grid stitched({ 8, 8, 12 });
    for (int32_t z = 1; z <= 9; ++z) {
        for (int32_t y = 1; y <= 6; ++y) {
            for (int32_t x = 1; x <= 6; ++x) {
                if (!((x == 3 || x == 4) && y == 3 && z >= 3 && z <= 6)) {
                    stitched.set({ x, y, z });
                }
            }
        }
    }
    verify_marching_cubes(stitched, origin, 0.25f);

    // Non-contiguous Z-slices separated by empty block layers (bz = 0, gap at bz = 1..2, occupied at bz = 3..4).
    voxel::Grid gapped({ 8, 8, 20 });
    for (int32_t z : { 0, 1, 2, 13, 14, 15, 16, 17 }) {
        for (int32_t y = 1; y <= 5; ++y) {
            for (int32_t x = 1; x <= 5; ++x) {
                gapped.set({ x, y, z });
            }
        }
    }
    verify_marching_cubes(gapped, origin, 0.5f);

    // Dense random volume exercising >1024 edges per Z-slice (EdgeTable::grow) and slice handoff.
    voxel::Grid dense({ 24, 24, 24 });
    uint32_t state = 0x9e3779b9u;
    for (int32_t z = 1; z < 23; ++z) {
        for (int32_t y = 1; y < 23; ++y) {
            for (int32_t x = 1; x < 23; ++x) {
                state = state * 1664525u + 1013904223u;
                if ((state >> 24) < 120) {
                    dense.set({ x, y, z });
                }
            }
        }
    }
    verify_marching_cubes(dense, origin, 0.25f);
}
} // namespace
int main() {
    try {
        center_bounds();
        gaussian_bounds();
        compact_block_bounds();
        voxel_geometry();
        voxel_selection();
        sh_rotation();
        coplanar_mesh();
        voxel_faces_mesh();
        marching_cubes_mesh();
        std::cout << "Geometry contracts passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
