#include "voxel/voxelize.h"
#include <gpu/context.h>
#include <io/json.h>
#include <spatial/sh_rotation.h>
#include <splat/splat_lod.h>
#include <storage/tiered_cache.h>
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <limits>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

using namespace splat_transform;
namespace {
static_assert(!splat::lod::requires_gpu(splat::lod::BackendType::Cpu));
static_assert(splat::lod::requires_gpu(splat::lod::BackendType::Gpu));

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
    for (const auto backend : { splat::lod::BackendType::Cpu, splat::lod::BackendType::Gpu }) {
        const auto lod =
            splat::lod::generate_blocked_lod({}, levels, 1, splat::block::SplitNormal::None, true, backend);
        require(
            lod.blocks.size() == 1 && lod.blocks[0].bounds.min().isZero(0) && lod.blocks[0].bounds.max().isZero(0),
            "Empty LOD metadata must keep zero bounds"
        );
        require(
            splat::lod::generate_single_lod({}, 100, splat::block::SplitNormal::None, backend).empty(),
            "Empty single LOD must remain empty"
        );
    }
    splat::Splat data(5, 0);
    data.set_mean(0, { -2, 3, 7 });
    data.set_mean(1, { 4, -1, 5 });
    data.set_mean(2, { 0, 2, -3 });
    data.set_mean(3, { 100, 100, 100 });
    data.set_mean(4, { -1, 1, 2 });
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
    data.set_mean(3, Eigen::Vector3f::Constant(std::numeric_limits<float>::quiet_NaN()));
    const auto finite = splat::bounds(data);
    require(
        finite.min() == Eigen::Vector3f(-2, -1, -3) && finite.max() == Eigen::Vector3f(4, 3, 7),
        "NaN centers changed min/max accumulation"
    );
    data.set_attribute(0, splat::X, -std::numeric_limits<float>::infinity());
    data.set_attribute(1, splat::X, std::numeric_limits<float>::infinity());
    require(
        std::isinf(splat::bounds(data).min().x()) && std::isinf(splat::bounds(data).max().x()),
        "Infinite center bounds were narrowed"
    );
    require(
        splat::morton_order(data) == std::vector<uint32_t> { 0, 1, 2, 3, 4 },
        "Nonfinite Morton ranges must preserve input order"
    );
    splat::Splat ties(4, 0);
    ties.set_attribute(0, splat::X, 1);
    ties.set_attribute(2, splat::X, 1);
    require(splat::morton_order(ties) == std::vector<uint32_t> { 1, 3, 0, 2 }, "Morton ties lost stable input order");

    splat::Splat upper_face(10, 0);
    upper_face.set_mean(0, { 0, 0, 0 });
    for (size_t i = 1; i < upper_face.size(); ++i) {
        upper_face.set_mean(i, { 10, 10, 10 });
    }
    const auto dense_upper = splat::dense_bounds(upper_face, 0.8f);
    require(
        dense_upper.min().allFinite() && dense_upper.max().allFinite() &&
            (dense_upper.min().array() <= dense_upper.max().array()).all(),
        "Upper-face dense_bounds emitted an inverted bounding box"
    );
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

    const float abs_area = splat::Gaussian::area(Eigen::Vector3f(-1.0f, 2.0f, -3.0f));
    require(
        std::isfinite(abs_area) && abs_area == splat::Gaussian::area(Eigen::Vector3f(1.0f, 2.0f, 3.0f)),
        "Gaussian::area must use absolute scales"
    );
}
void compact_block_bounds() {
    for (const auto normal : { splat::block::SplitNormal::None, splat::block::SplitNormal::Y }) {
        splat::Splat input(40, 0);
        const auto rotation = Eigen::Quaternionf(Eigen::AngleAxisf(std::acos(-1.0f) / 4, Eigen::Vector3f::UnitZ()));
        for (size_t i = 0; i < input.size(); ++i) {
            input.set_mean(i, { i < 20 ? -20.0f : 20.0f, 0, 0 });
            input.set_scale(i, { 0.1f, 0.2f, 0.05f });
            input.set_rotation(i, rotation);
            input.set_opacity(i, 1);
        }
        // Each leaf keeps all twenty Gaussians, but its bounds exclude the largest one.
        input.set_scale(0, { 2, 1, 0.5f });
        input.set_scale(20, { 2, 1, 0.5f });
        input.prepare_lod();
        const auto blocks = splat::block::split(std::move(input), 0.5f, normal);
        require(blocks.size() == 2, "Separated Gaussian clusters must form two blocks");
        for (const auto& block : blocks) {
            require(block.size() == 20, "Block splitting changed the cluster membership");
            const auto center = block.mean(0);
            const Eigen::Vector3f expected_extent(3 * std::sqrt(0.025f), 3 * std::sqrt(0.025f), 0.15f);
            require(
                block.bounding_box.min().isApprox(center - expected_extent, 1e-6f) &&
                    block.bounding_box.max().isApprox(center + expected_extent, 1e-6f),
                "Compact block bounds must use the rotated extents of the retained ninety-five percent"
            );
            size_t outside = 0;
            for (size_t i = 0; i < block.size(); ++i) {
                outside += !block.bounding_box.contains(block.get(i).bounding_box());
            }
            require(outside == 1, "The largest Gaussian must remain in the block without expanding its compact bounds");
        }
    }

    // Zero-volume (large UTM coordinates + tiny scales) and flat 2DGS surfels must split cleanly.
    for (const auto normal : { splat::block::SplitNormal::None, splat::block::SplitNormal::Y }) {
        splat::Splat utm(40, 0);
        for (size_t i = 0; i < utm.size(); ++i) {
            const float offset = i < 20 ? 0.0f : 100.0f;
            utm.set_mean(i, { 500000.0f + offset, 4000000.0f + offset, 100.0f + offset });
            utm.set_scale(i, { 1e-5f, 1e-5f, 1e-5f });
            utm.set_opacity(i, 1.0f);
        }
        utm.prepare_lod();
        const auto blocks = splat::block::split(std::move(utm), 0.5f, normal);
        require(
            blocks.size() == 2 && blocks[0].size() == 20 && blocks[1].size() == 20,
            "Zero-volume UTM splats collapsed instead of splitting into two blocks"
        );
    }

    {
        splat::Splat flat(40, 0);
        for (size_t i = 0; i < flat.size(); ++i) {
            flat.set_mean(i, { i < 20 ? -10.0f : 10.0f, 0.0f, 0.0f });
            flat.set_scale(i, { 0.5f, 0.0f, 0.25f });
            flat.set_opacity(i, 1.0f);
        }
        flat.prepare_lod();
        require(
            flat.scale(0).x() == 0.5f && flat.scale(0).z() == 0.25f && flat.scale(0).y() > 0.0f,
            "prepare_lod wiped valid axes on flat 2DGS splats"
        );
        const auto blocks = splat::block::split(std::move(flat), 0.5f, splat::block::SplitNormal::None);
        require(
            blocks.size() == 2 && blocks[0].size() == 20 && blocks[1].size() == 20,
            "Flat 2DGS splats collapsed during block::split"
        );
    }

    // Extreme-scale LOD reduction must not throw NaN decomposition errors on either CPU or GPU backend.
    for (const auto backend : { splat::lod::BackendType::Cpu, splat::lod::BackendType::Gpu }) {
        for (const float extreme_scale : { 1e-20f, 1e15f }) {
            splat::Splat extreme(2100, 0);
            for (size_t i = 0; i < extreme.size(); ++i) {
                extreme.set_mean(i, { static_cast<float>(i % 50) * 0.1f, static_cast<float>(i / 50) * 0.1f, 0.0f });
                extreme.set_scale(i, { extreme_scale, extreme_scale, extreme_scale });
                extreme.set_opacity(i, 0.8f);
            }
            const auto reduced = splat::lod::generate_single_lod(
                std::move(extreme), 1000, splat::block::SplitNormal::None, backend
            );
            for (size_t i = 0; i < reduced.size(); ++i) {
                require(reduced.get(i).validate(0.005f), "Extreme-scale LOD emitted an invalid Gaussian");
            }
        }
    }

    // Split <= 2000 leaf with !retain_base_level prunes low-opacity splats; 0-survivor block emits no 0-row chunk.
    for (const auto backend : { splat::lod::BackendType::Cpu, splat::lod::BackendType::Gpu }) {
        {
            splat::Splat mixed(2600, 0);
            for (size_t i = 0; i < mixed.size(); ++i) {
                const bool small_leaf = i >= 2200;
                mixed.set_mean(i, { small_leaf ? 50.0f : -50.0f, static_cast<float>(i % 32) * 0.05f, 0.0f });
                mixed.set_scale(i, { 0.05f, 0.05f, 0.05f });
                mixed.set_opacity(i, (small_leaf && (i % 2 == 0)) ? 0.001f : 0.8f);
            }
            constexpr std::array levels {
                splat::lod::SplatLevelParameters { 1.0f, 1.0f },
                splat::lod::SplatLevelParameters { 0.5f, 1.0f }
            };
            const auto blocked = splat::lod::generate_blocked_lod(
                std::move(mixed), levels, 0.85f, splat::block::SplitNormal::None, false, backend
            );
            require(blocked.blocks.size() == 2, "Mixed leaf test did not produce two blocks");
            for (const auto& block : blocked.blocks) {
                const auto& level1 = blocked.splats[block.references[1]];
                for (size_t i = 0; i < level1.size(); ++i) {
                    require(level1.opacity(i) >= 0.005f, "Split <= 2000 leaf leaked low-opacity splats");
                }
            }
        }
        {
            splat::Splat invisible(2200, 0);
            for (size_t i = 0; i < invisible.size(); ++i) {
                invisible.set_mean(i, { static_cast<float>(i) * 0.01f, 0.0f, 0.0f });
                invisible.set_scale(i, { 0.05f, 0.05f, 0.05f });
                invisible.set_opacity(i, 0.001f);
            }
            constexpr std::array levels {
                splat::lod::SplatLevelParameters { 1.0f, 1.0f },
                splat::lod::SplatLevelParameters { 0.5f, 1.0f }
            };
            const auto blocked = splat::lod::generate_blocked_lod(
                std::move(invisible), levels, 1.0f, splat::block::SplitNormal::None, true, backend
            );
            for (const auto& s : blocked.splats) {
                require(!s.empty(), "generate_blocked_lod pushed an empty 0-row chunk");
            }
        }
    }
}
void split_random_vs_morton_and_plane_culling() {
    // Multi-page (> 140,000 SH1 rows = 3 pages) block::split parity across:
    // 1) Completely uniformly shuffled random order vs Morton-sorted spatial order,
    // 2) Boundary-straddling rotated ellipsoids, non-unit quaternions, zero/negative scales,
    // 3) Both compute_leaf_bounds = true and compute_leaf_bounds = false under tight L2 spill budget.
    constexpr size_t N = 140000;
    auto build_cloud = [&]() {
        splat::Splat cloud(N, 1);
        uint32_t rng = 0xA5A5F00Du;
        auto next_u01 = [&]() -> float {
            rng = rng * 1664525u + 1013904223u;
            return static_cast<float>(rng >> 8) * (1.0f / 16777216.0f);
        };
        for (size_t page = 0; page < cloud.page_count(); ++page) {
            auto chunk = cloud.pin_write_chunk(page, splat::ColAll, true);
            auto xs = chunk.x(), ys = chunk.y(), zs = chunk.z(), alphas = chunk.alpha();
            auto sxs = chunk.scale_x(), sys = chunk.scale_y(), szs = chunk.scale_z();
            auto qxs = chunk.quat_x(), qys = chunk.quat_y(), qzs = chunk.quat_z(), qws = chunk.quat_w();
            auto rs = chunk.red(), gs = chunk.green(), bs = chunk.blue();
            for (size_t local = 0; local < chunk.count(); ++local) {
                const size_t i = chunk.start_row() + local;
                // Mix 4 spatial quadrants + intentional split-plane straddlers near x=0, y=0, z=0.
                const bool straddler = (i % 17 == 0);
                xs[local] = straddler ? (next_u01() - 0.5f) * 0.08f : ((i & 1) ? 10.0f : -10.0f) + (next_u01() - 0.5f) * 4.0f;
                ys[local] = straddler ? (next_u01() - 0.5f) * 0.08f : ((i & 2) ? 10.0f : -10.0f) + (next_u01() - 0.5f) * 4.0f;
                zs[local] = straddler ? (next_u01() - 0.5f) * 0.08f : ((i & 4) ? 5.0f : -5.0f) + (next_u01() - 0.5f) * 2.0f;
                sxs[local] = (i % 53 == 0) ? -0.15f : 0.05f + next_u01() * 0.1f;
                sys[local] = (i % 61 == 0) ? 0.0f : 0.04f + next_u01() * 0.08f;
                szs[local] = 0.03f + next_u01() * 0.07f;

                Eigen::Quaternionf q(
                    Eigen::AngleAxisf(next_u01() * 3.1415926f, Eigen::Vector3f(0.4f, -0.7f, 0.5f).normalized())
                );
                q.normalize();
                // Exercise non-unit quaternions on a subset of rows to test fallback path parity.
                const float q_scale = (i % 41 == 0) ? 1.35f : ((i % 43 == 0) ? 0.65f : 1.0f);
                qxs[local] = q.x() * q_scale;
                qys[local] = q.y() * q_scale;
                qzs[local] = q.z() * q_scale;
                qws[local] = q.w() * q_scale;

                // Encode unique row tag in red/alpha/sh_rest to verify lossless permutation across multi-page scatter.
                rs[local] = static_cast<float>(i);
                gs[local] = static_cast<float>(i % 1024) * 0.25f;
                bs[local] = -static_cast<float>(i % 512) * 0.5f;
                alphas[local] = 0.85f;
                auto sh = chunk.sh_row(local);
                for (size_t k = 0; k < sh.size(); ++k) {
                    sh[k] = static_cast<float>((i + k) % 251) * 0.01f;
                }
            }
        }
        return cloud;
    };

    for (const auto normal : { splat::block::SplitNormal::None, splat::block::SplitNormal::Z }) {
        storage::ScopedCacheScope scope(
            storage::TieredCacheConfig { .memory_limit_bytes = 12ULL * 1024ULL * 1024ULL, .cache_dir = {} }
        );
        splat::Splat random_cloud = build_cloud();
        const auto morton_perm = splat::morton_order(random_cloud);
        splat::Splat morton_cloud = random_cloud.select(morton_perm);

        random_cloud.compute_bounding_box();
        morton_cloud.compute_bounding_box();
        require(
            random_cloud.bounding_box.min().isApprox(morton_cloud.bounding_box.min(), 1e-5f) &&
                random_cloud.bounding_box.max().isApprox(morton_cloud.bounding_box.max(), 1e-5f),
            "Bounding box differed between random and Morton-ordered clouds"
        );
        // Align root bounding box identically so octree split planes match bit-for-bit.
        morton_cloud.bounding_box = random_cloud.bounding_box;

        splat::Splat random_copy = random_cloud;
        const auto random_leaves = splat::block::split(std::move(random_cloud), 0.28f, normal, true);
        const auto random_no_bbox = splat::block::split(std::move(random_copy), 0.28f, normal, false);
        const auto morton_leaves = splat::block::split(std::move(morton_cloud), 0.28f, normal, true);

        require(
            random_leaves.size() > 1 && random_leaves.size() == morton_leaves.size() &&
                random_leaves.size() == random_no_bbox.size(),
            "Leaf count diverged between random order, Morton order, or compute_leaf_bounds=false"
        );

        std::vector<uint8_t> seen(N, 0);
        size_t total_rows = 0;
        for (size_t l = 0; l < random_leaves.size(); ++l) {
            require(
                random_leaves[l].size() == morton_leaves[l].size() &&
                    random_leaves[l].size() == random_no_bbox[l].size(),
                "Per-leaf Gaussian count diverged between random order and Morton order"
            );
            require(
                random_leaves[l].bounding_box.min().isApprox(morton_leaves[l].bounding_box.min(), 1e-5f) &&
                    random_leaves[l].bounding_box.max().isApprox(morton_leaves[l].bounding_box.max(), 1e-5f),
                "Compact leaf bounding box diverged between random order and Morton order"
            );
            total_rows += random_leaves[l].size();

            std::vector<uint32_t> ids_rand, ids_morton;
            ids_rand.reserve(random_leaves[l].size());
            ids_morton.reserve(morton_leaves[l].size());
            for (size_t p = 0; p < random_leaves[l].page_count(); ++p) {
                const auto cr = random_leaves[l].pin_read_chunk(p, splat::ColAll);
                const auto cn = random_no_bbox[l].pin_read_chunk(p, splat::ColAll);
                const auto cm = morton_leaves[l].pin_read_chunk(p, splat::ColAll);
                for (size_t r = 0; r < cr.count(); ++r) {
                    require(
                        cr.red()[r] == cn.red()[r] && cr.sh_row(r)[0] == cn.sh_row(r)[0] &&
                            cr.sh_row(r)[8] == cn.sh_row(r)[8],
                        "compute_leaf_bounds=false scatter output differed from compute_leaf_bounds=true"
                    );
                    const auto id_r = static_cast<uint32_t>(cr.red()[r]);
                    const auto id_m = static_cast<uint32_t>(cm.red()[r]);
                    require(id_r < N && seen[id_r] == 0, "Duplicate or out-of-range Gaussian ID in split output");
                    seen[id_r] = 1;
                    ids_rand.push_back(id_r);
                    ids_morton.push_back(id_m);
                }
            }
            // Within random_leaves[l], original row IDs must remain strictly increasing!
            require(
                std::is_sorted(ids_rand.begin(), ids_rand.end()),
                "Multi-page destination-parallel scatter broke deterministic source row ordering"
            );
            std::sort(ids_morton.begin(), ids_morton.end());
            require(ids_rand == ids_morton, "Leaf membership set differed between random and Morton inputs");
        }
        require(total_rows == N, "Total split rows did not equal input count");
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
    invalid.set(0, point);
    invalid.set_opacity(0, 1);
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
            auto point = source.get(i);
            point.mean = { static_cast<float>(i), static_cast<float>(i % 3), -static_cast<float>(i) };
            point.scale = { 0.1f, 0.2f, 0.3f };
            point.rotation.setIdentity();
            point.opacity = 0.8f;
            for (size_t j = 0; j < point.sh.size(); ++j) {
                point.sh[j] = static_cast<float>(i * 100 + j);
            }
            source.set(i, point);
        }
        for (const auto i : { 0, 3, 5, 7, 11 }) {
            source.set_attribute(i, splat::ScaleX, std::numeric_limits<float>::infinity());
        }
        source.set_opacity(10, voxel::ALPHA_THRESHOLD);
        const auto original = source;
        for (const std::vector<uint32_t>& indices :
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
            require(source.mean(i) == original.mean(i), "Voxel selection mutated shared input positions");
            const auto actual_point = source.get(i);
            const auto original_point = original.get(i);
            for (size_t j = 0; j < actual_point.sh.size(); ++j) {
                require(
                    actual_point.sh[j] == original_point.sh[j],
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
void lod_memory_limit_warning() {
    struct ScopedCerrCapture {
        std::ostringstream buffer;
        std::streambuf* previous;
        ScopedCerrCapture() : previous(std::cerr.rdbuf(this->buffer.rdbuf())) {}
        ~ScopedCerrCapture() { std::cerr.rdbuf(this->previous); }
        std::string str() const { return this->buffer.str(); }
    };

    auto make_two_cluster_cloud = []() {
        splat::Splat input(4200, 0);
        for (size_t i = 0; i < input.size(); ++i) {
            const bool right = i >= 2100;
            const size_t j = right ? (i - 2100) : i;
            const float dx = static_cast<float>(j % 15) * 0.05f;
            const float dy = static_cast<float>((j / 15) % 14) * 0.05f;
            const float dz = static_cast<float>(j / 210) * 0.05f;
            input.set_mean(
                i,
                right ? Eigen::Vector3f(20.3f + dx, 0.35f + dy, 0.55f + dz)
                      : Eigen::Vector3f(-21.0f + dx, -1.0f + dy, -1.0f + dz)
            );
            input.set_scale(i, { 0.02f, 0.02f, 0.02f });
            input.set_opacity(i, 0.8f);
        }
        return input;
    };

    auto make_single_cloud = []() {
        splat::Splat input(2400, 0);
        for (size_t i = 0; i < input.size(); ++i) {
            input.set_mean(
                i,
                { static_cast<float>(i % 16) * 0.1f, static_cast<float>((i / 16) % 15) * 0.1f,
                    static_cast<float>(i / 240) * 0.1f }
            );
            input.set_scale(i, { 0.05f, 0.05f, 0.05f });
            input.set_opacity(i, 0.8f);
        }
        return input;
    };

    constexpr std::array levels {
        splat::lod::SplatLevelParameters { 1.0f, 1.0f },
        splat::lod::SplatLevelParameters { 0.5f, 1.0f }
    };

    struct TestMode {
        splat::lod::BackendType backend;
        uint32_t gpu_index = 0;
    };
    std::vector<TestMode> modes { { splat::lod::BackendType::Cpu, 0 } };
    const auto devices = gpu::enumerate_devices();
    modes.push_back({ splat::lod::BackendType::Gpu, 0 });
    if (!devices.empty() && !devices[0].unified_memory) {
        for (const auto& dev : devices) {
            if (dev.unified_memory) {
                modes.push_back({ splat::lod::BackendType::Gpu, dev.index });
                break;
            }
        }
    }
    struct RestoreDefaultDevice {
        bool has_devices = false;
        ~RestoreDefaultDevice() {
            if (this->has_devices) {
                gpu::select_device(0);
            }
        }
    } restore_device { !devices.empty() };

    for (const auto [backend, gpu_index] : modes) {
        if (backend == splat::lod::BackendType::Gpu && !devices.empty()) {
            gpu::select_device(gpu_index);
        }
        // Tiny budget (512 KiB < ~1.5 MiB working set per 2100-row block): warns once across 2 blocks and completes cleanly.
        std::string blocked_tiny_err;
        std::array<size_t, 2> blocked_tiny_sizes {};
        {
            storage::ScopedCacheScope scope(
                storage::TieredCacheConfig { .memory_limit_bytes = 512ULL * 1024ULL, .cache_dir = {} }
            );
            splat::lod::BlockedSplat lod;
            {
                ScopedCerrCapture cerr_capture;
                lod = splat::lod::generate_blocked_lod(
                    make_two_cluster_cloud(), levels, 0.5f, splat::block::SplitNormal::None, /*retain_base_level=*/true,
                    backend
                );
                blocked_tiny_err = cerr_capture.str();
            }
            require(lod.blocks.size() == 2, "Two-cluster LOD under tiny budget must keep 2 blocks");
            for (size_t b = 0; b < lod.blocks.size(); ++b) {
                const auto& reduced = lod.splats[lod.blocks[b].references[1]];
                blocked_tiny_sizes[b] = reduced.size();
                require(reduced.size() > 0 && reduced.size() <= 1050, "Tiny-budget blocked LOD failed to reduce block");
                for (size_t i = 0; i < reduced.size(); ++i) {
                    require(reduced.get(i).validate(0.005f), "Tiny-budget blocked LOD emitted invalid Gaussian");
                }
            }
        }
        const auto blocked_warn_pos = blocked_tiny_err.find("exceeds memoryLimit");
        require(
            blocked_warn_pos != std::string::npos &&
                blocked_tiny_err.find("exceeds memoryLimit", blocked_warn_pos + 1) == std::string::npos &&
                blocked_tiny_err.find("maxChunkCounts") != std::string::npos,
            "Blocked LOD under tiny memoryLimit must emit exceeds memoryLimit + maxChunkCounts warning once"
        );

        // Unsplit generate_single_lod under tiny budget warns once (without maxChunkCounts) and completes cleanly.
        std::string single_tiny_err;
        size_t single_tiny_size = 0;
        {
            storage::ScopedCacheScope scope(
                storage::TieredCacheConfig { .memory_limit_bytes = 512ULL * 1024ULL, .cache_dir = {} }
            );
            splat::Splat reduced;
            {
                ScopedCerrCapture cerr_capture;
                reduced = splat::lod::generate_single_lod(
                    make_single_cloud(), 1200, splat::block::SplitNormal::None, backend
                );
                single_tiny_err = cerr_capture.str();
            }
            single_tiny_size = reduced.size();
            require(single_tiny_size > 0 && single_tiny_size <= 1200, "Tiny-budget single LOD failed to reduce");
            for (size_t i = 0; i < reduced.size(); ++i) {
                require(reduced.get(i).validate(0.005f), "Tiny-budget single LOD emitted invalid Gaussian");
            }
        }
        const auto single_warn_pos = single_tiny_err.find("exceeds memoryLimit");
        require(
            single_warn_pos != std::string::npos &&
                single_tiny_err.find("exceeds memoryLimit", single_warn_pos + 1) == std::string::npos &&
                single_tiny_err.find("maxChunkCounts") == std::string::npos,
            "Single LOD under tiny memoryLimit must emit exceeds memoryLimit warning once without maxChunkCounts"
        );

        // Intermediate budget (1.25 MiB: above ~837 KiB mean warning estimate, below ~1,477 KiB admission estimate
        // per 2100-row SH0 block): serializes blocks safely while emitting no user-facing warning.
        std::string intermediate_err;
        {
            storage::ScopedCacheScope scope(
                storage::TieredCacheConfig { .memory_limit_bytes = 1280ULL * 1024ULL, .cache_dir = {} }
            );
            splat::lod::BlockedSplat blocked;
            {
                ScopedCerrCapture cerr_capture;
                blocked = splat::lod::generate_blocked_lod(
                    make_two_cluster_cloud(), levels, 0.5f, splat::block::SplitNormal::None, /*retain_base_level=*/true,
                    backend
                );
                intermediate_err = cerr_capture.str();
            }
            require(blocked.blocks.size() == 2, "Intermediate-budget blocked LOD block count mismatch");
            for (size_t b = 0; b < blocked.blocks.size(); ++b) {
                require(
                    blocked.splats[blocked.blocks[b].references[1]].size() == blocked_tiny_sizes[b],
                    "Intermediate-budget blocked LOD count diverged from tiny-budget run"
                );
            }
        }
        require(
            intermediate_err.find("exceeds memoryLimit") == std::string::npos,
            "Intermediate memoryLimit above mean working-set estimate must not emit exceeds memoryLimit warning"
        );

        // Sufficient budget (64 MiB) matches tiny-budget counts and emits no warning.
        std::string sufficient_err;
        {
            storage::ScopedCacheScope scope(
                storage::TieredCacheConfig { .memory_limit_bytes = 64ULL * 1024ULL * 1024ULL, .cache_dir = {} }
            );
            splat::lod::BlockedSplat blocked;
            splat::Splat single;
            {
                ScopedCerrCapture cerr_capture;
                blocked = splat::lod::generate_blocked_lod(
                    make_two_cluster_cloud(), levels, 0.5f, splat::block::SplitNormal::None, /*retain_base_level=*/true,
                    backend
                );
                single = splat::lod::generate_single_lod(
                    make_single_cloud(), 1200, splat::block::SplitNormal::None, backend
                );
                sufficient_err = cerr_capture.str();
            }
            require(blocked.blocks.size() == 2, "Sufficient-budget blocked LOD block count mismatch");
            for (size_t b = 0; b < blocked.blocks.size(); ++b) {
                require(
                    blocked.splats[blocked.blocks[b].references[1]].size() == blocked_tiny_sizes[b],
                    "Tiny-budget blocked LOD count diverged from sufficient-budget run"
                );
            }
            require(single.size() == single_tiny_size, "Tiny-budget single LOD count diverged from sufficient-budget run");
        }
        require(
            sufficient_err.find("exceeds memoryLimit") == std::string::npos,
            "Sufficient memoryLimit must not emit exceeds memoryLimit warning"
        );
    }
}
} // namespace
int main() {
    gpu::DeviceGuard device_guard;
    try {
        center_bounds();
        gaussian_bounds();
        compact_block_bounds();
        split_random_vs_morton_and_plane_culling();
        lod_memory_limit_warning();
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
