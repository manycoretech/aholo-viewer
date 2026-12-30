#include "spatial/cluster_gpu.h"
#include "spatial/emeans_gpu.h"
#include "voxel/grid.h"
#include "voxel/voxelize.h"
#include <gpu/compute.h>
#include <gpu/context.h>
#include <io/file.h>
#include <pipeline/runner.h>
#include <splat/splat_lod.h>
#include <utility/string.h>
#include <storage/tiered_cache.h>
#include <algorithm>
#include <bit>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <limits>
#include <numeric>

using namespace splat_transform;
namespace {
splat::Splat feature_splats(
    const Eigen::Matrix<float, Eigen::Dynamic, Eigen::Dynamic, Eigen::RowMajor>& matrix, uint32_t degree
) {
    splat::Splat result(static_cast<size_t>(matrix.rows()), degree);
    const auto coefficients = result.sh_count() / 3;
    for (size_t page = 0; page < result.page_count(); ++page) {
        auto chunk = result.pin_write_chunk(page, splat::ColSH, true);
        for (size_t local = 0; local < chunk.count(); ++local) {
            const size_t row = chunk.start_row() + local;
            const auto sh = chunk.sh_row(local);
            for (size_t channel = 0; channel < 3; ++channel) {
                for (size_t coefficient = 0; coefficient < coefficients; ++coefficient) {
                    sh[coefficient * 3 + channel] = matrix(row, channel * coefficients + coefficient);
                }
            }
        }
    }
    return result;
}
voxel::Grid reference_dilation(const voxel::Grid& grid, Eigen::Vector3i radius) {
    voxel::Grid result(grid.size);
    for (int32_t z = 0; z < grid.size[2]; ++z) {
        for (int32_t y = 0; y < grid.size[1]; ++y) {
            for (int32_t x = 0; x < grid.size[0]; ++x) {
                if (grid.get({ x, y, z })) {
                    for (int32_t dz = -radius[2]; dz <= radius[2]; ++dz) {
                        for (int32_t dy = -radius[1]; dy <= radius[1]; ++dy) {
                            for (int32_t dx = -radius[0]; dx <= radius[0]; ++dx) {
                                result.set({ x + dx, y + dy, z + dz });
                            }
                        }
                    }
                }
            }
        }
    }
    return result;
}
void emeans_assignment_tiles(uint32_t degree, bool large = false) {
    // The large SH3 fixture also exercises labels beyond the 16-bit palette limit.
    const uint32_t rows = large ? 90113 : 287, entries = large ? 65539 : 131;
    const auto columns = splat::SH_COUNTS.at(degree);
    decltype(spatial::Clustering::centroids) centers(entries, columns), points(rows, columns);
    centers.setZero();
    for (uint32_t entry = 0; entry < entries; ++entry) {
        for (uint32_t bit = 0; bit < static_cast<uint32_t>(std::bit_width(entries - 1)); ++bit) {
            centers(entry, columns - 1 - bit) = entry & (1u << bit) ? 1.0f : -1.0f;
        }
    }
    centers.row(entries - 1) = centers.row(0); // Equal distances across centroid tiles.
    std::vector<uint32_t> expected(rows);
    for (uint32_t row = 0; row < rows; ++row) {
        points.row(row) = centers.row(row % entries).array() + 0.125f;
        expected[row] = row % entries == entries - 1 ? 0 : row % entries;
    }
    const auto source = feature_splats(points, degree);
    const std::vector<float> weights(rows, 1.0f);
    std::vector<uint32_t> order(rows);
    std::iota(order.rbegin(), order.rend(), 0);
    const spatial::FeatureView features(source);
    const auto workspace = spatial::EmeansWorkspace::for_device(features, entries, large ? 32768 : 143);
    spatial::EmeansGpu session(features, weights, order, workspace);
    session.begin(centers);
    session.batch(11, rows, 1, true); // Nonzero offsets, wrapped chunks and a partial 128-row group.
    const auto result = session.finish();
    if (result.labels != expected) {
        throw std::runtime_error("Tiled e-means assignment lost the nearest label or its tie order");
    }
    if (!result.centroids.topRows(entries - 1).isApprox((centers.topRows(entries - 1).array() + 0.125f).matrix())) {
        throw std::runtime_error("Tiled e-means assignment lost part of the closing batch");
    }
}
void emeans_device_updates(uint32_t degree) {
    constexpr size_t rows = 271;
    splat::Splat source(rows, degree);
    const auto columns = source.sh_count();
    std::vector<uint32_t> order(rows);
    std::iota(order.rbegin(), order.rend(), 0);
    std::vector<float> weights(rows);
    auto pattern = [](size_t column) { return (column % 7 + 1) * 0.125f; };
    auto signal = [](size_t index) {
        if (index < 96) {
            return 3;
        }
        if (index < 192) {
            return 11;
        }
        return index < 259 ? 6 : 0;
    };
    for (size_t index = 0; index < rows; ++index) {
        auto row = order[index];
        weights[row] = index % 5 ? (index % 3 + 1) * 0.25f : 0;
        for (size_t column = 0; column < columns; ++column) {
            source.set_attribute(
                row, splat::ShOffset + (column % (columns / 3)) * 3 + column / (columns / 3),
                signal(index) * pattern(column)
            );
        }
    }
    decltype(spatial::Clustering::centroids) seeds(3, columns);
    for (size_t column = 0; column < columns; ++column) {
        seeds.col(column) << 0, 8 * pattern(column), 100 * pattern(column);
    }
    const spatial::FeatureView features(source);
    // All 271 labels exceed this single binding. Each chunk's points and labels must fit independently.
    const auto workspace = spatial::EmeansWorkspace::plan(rows, columns, 3, 97, { 1024, 65535, 1024 * 1024 });
    spatial::EmeansGpu session(features, weights, order, workspace);
    session.begin(seeds);
    session.batch(0, 192, 1, false);
    session.batch(192, 81, 0.25f, false);
    std::array<double, 2> initial_mass {};
    double second_mass = 0, second_sum = 0, total_mass = 0, total_sum = 0;
    for (size_t index = 0; index < rows; ++index) {
        const auto weight = weights[order[index]];
        total_mass += weight;
        total_sum += weight * signal(index);
        if (index < 192) {
            initial_mass[index < 96 ? 0 : 1] += weight;
        }
        if (index >= 192 || index < 2) {
            second_mass += weight;
            second_sum += weight * signal(index);
        }
    }
    std::array<float, 3> usage {};
    session.revive(usage, [](std::span<const float>) { return std::vector<spatial::EmeansGpu::Split> { { 1, 2 } }; });
    const double retained = 0.75 * initial_mass[0];
    if (std::abs(usage[0] - (retained + 0.25 * second_mass)) > 1e-5 ||
        std::abs(usage[1] - 0.75 * initial_mass[1]) > 1e-5 || usage[2] != 0.75f / 65536) {
        throw std::runtime_error("GPU EMA did not preserve weighted mass across chunks and wraparound");
    }
    const auto result = session.finish();
    for (size_t index = 0; index < rows; ++index) {
        if (result.labels[order[index]] != (signal(index) == 11 ? 1u : 0u)) {
            throw std::runtime_error("GPU labels do not follow the preceding EMA centers in the original row order");
        }
    }
    const double center = (retained * 3 + 0.25 * second_sum) / usage[0];
    for (size_t column = 0; column < columns; ++column) {
        const auto offset = column % 2 ? -1e-4 : 1e-4;
        if (std::abs(result.centroids(0, column) - center * pattern(column)) > 1e-5 ||
            std::abs(result.centroids(1, column) - 11 * pattern(column) * (1 - offset)) > 1e-5 ||
            std::abs(result.centroids(2, column) - 11 * pattern(column) * (1 + offset)) > 1e-5) {
            throw std::runtime_error("GPU EMA or split differs from the weighted CPU reference");
        }
    }
    session.begin(seeds.topRows(1));
    session.batch(137, rows, 1, true);
    const auto closed = session.finish();
    for (size_t column = 0; column < columns; ++column) {
        if (std::abs(closed.centroids(0, column) - total_sum / total_mass * pattern(column)) > 1e-5) {
            throw std::runtime_error("Reused GPU workspace lost the closing weighted sums");
        }
    }
    // Leave a training pass in flight. Destroying the session must retire its command buffers.
    session.begin(seeds);
    session.batch(17, rows, 1, false);
}

void voxel_session_lifetimes(const voxel::Gaussian& gaussian) {
    const gpu::ComputeDevice device;
    const auto initial = device.allocation_bytes();
    const auto run = [&](voxel::VoxelSession& session) {
        const auto result = session.candidates(std::span(&gaussian, 1), { 0, 0, 0 }, 1, { 2, 2, 2 });
        if (result.indices != std::vector<uint32_t> { 0 } || result.counts[0] != 1) {
            throw std::runtime_error("Voxel session reuse changed candidate output");
        }
    };
    {
        voxel::VoxelSession session;
        run(session);
        const auto retained = device.allocation_bytes();
        run(session);
        if (retained <= initial || device.allocation_bytes() != retained) {
            throw std::runtime_error("Voxel task did not retain and reuse its allocations");
        }
        {
            voxel::VoxelSession second;
            run(second);
            if (device.allocation_bytes() <= retained) {
                throw std::runtime_error("Concurrent voxel sessions shared task allocations");
            }
        }
        if (device.allocation_bytes() != retained) {
            throw std::runtime_error("Ending a voxel session changed another task's allocations");
        }
        {
            Eigen::Matrix<float, Eigen::Dynamic, Eigen::Dynamic, Eigen::RowMajor> points(8, 9), centroids(2, 9);
            points.topRows(4).setZero();
            points.bottomRows(4).setOnes();
            centroids.row(0).setZero();
            centroids.row(1).setOnes();
            const auto input = feature_splats(points, 1);
            spatial::ClusterSession cluster(spatial::FeatureView(input), 2);
            const auto combined = device.allocation_bytes();
            for (int32_t iteration = 0; iteration < 3; ++iteration) {
                if (cluster.assign(centroids) != std::vector<uint32_t> { 0, 0, 0, 0, 1, 1, 1, 1 }) {
                    throw std::runtime_error("Voxel and clustering sessions changed each other's output");
                }
                run(session);
                if (combined <= retained || device.allocation_bytes() != combined) {
                    throw std::runtime_error("Voxel and clustering sessions changed each other's allocations");
                }
            }
        }
        if (device.allocation_bytes() != retained) {
            throw std::runtime_error("Ending clustering changed active voxel allocations");
        }
        run(session);
    }
    if (device.allocation_bytes() != initial || gpu::ComputeDevice() != device) {
        throw std::runtime_error("Voxel task retained buffers or changed the guard-owned context");
    }
    bool rejected = false;
    try {
        voxel::VoxelSession session;
        run(session);
        session.dilate_blocks({}, { 1, 4, 4 }, { 1, 1, 1 });
    } catch (const std::runtime_error& error) {
        rejected = std::string_view(error.what()) == "Invalid GPU dilation grid or packed blocks";
    }
    if (!rejected || device.allocation_bytes() != initial) {
        throw std::runtime_error("Failed voxel task retained buffers or hid its processing error");
    }
    std::cout << "Voxel task allocation reuse, isolation, and release passed\n";
}

struct CloudMoments {
    Eigen::Vector3d centroid = Eigen::Vector3d::Zero();
    double cov_trace = 0.0;
    Eigen::Vector3d mean_dc = Eigen::Vector3d::Zero();
    double sh_rest_rms = 0.0;
};

void validate_gpu_lod_splat(const splat::Splat& cloud, const char* label) {
    for (size_t page = 0; page < cloud.page_count(); ++page) {
        const auto chunk = cloud.pin_read_chunk(page, splat::ColAll, storage::PinHint::Streaming);
        const auto xs = chunk.x(), ys = chunk.y(), zs = chunk.z(), alphas = chunk.alpha();
        const auto sxs = chunk.scale_x(), sys = chunk.scale_y(), szs = chunk.scale_z();
        const auto qxs = chunk.quat_x(), qys = chunk.quat_y(), qzs = chunk.quat_z(), qws = chunk.quat_w();
        const auto rs = chunk.red(), gs = chunk.green(), bs = chunk.blue();
        for (size_t i = 0; i < chunk.count(); ++i) {
            const bool finite_geom =
                std::isfinite(xs[i]) && std::isfinite(ys[i]) && std::isfinite(zs[i]) &&
                std::isfinite(alphas[i]) && alphas[i] >= 0.005f && alphas[i] <= 1.0001f &&
                std::isfinite(sxs[i]) && std::isfinite(sys[i]) && std::isfinite(szs[i]) &&
                sxs[i] > 0.0f && sys[i] > 0.0f && szs[i] > 0.0f &&
                std::isfinite(qxs[i]) && std::isfinite(qys[i]) && std::isfinite(qzs[i]) && std::isfinite(qws[i]) &&
                std::isfinite(rs[i]) && std::isfinite(gs[i]) && std::isfinite(bs[i]);
            if (!finite_geom) {
                throw std::runtime_error(std::string(label) + ": non-finite or out-of-range Gaussian attribute");
            }
            const float qn = std::sqrt(qxs[i] * qxs[i] + qys[i] * qys[i] + qzs[i] * qzs[i] + qws[i] * qws[i]);
            if (!std::isfinite(qn) || qn < 0.99f || qn > 1.01f) {
                throw std::runtime_error(std::string(label) + ": merged quaternion is not unit-normalized");
            }
            for (const float coeff : chunk.sh_row(i)) {
                if (!std::isfinite(coeff)) {
                    throw std::runtime_error(std::string(label) + ": non-finite higher-order SH coefficient");
                }
            }
        }
    }
}

void assert_bitwise_equal_lod_splat(const splat::Splat& a, const splat::Splat& b, const char* label) {
    if (a.size() != b.size() || a.sh_degree != b.sh_degree) {
        throw std::runtime_error(std::string(label) + ": row count or SH degree mismatch");
    }
    for (size_t page = 0; page < a.page_count(); ++page) {
        const auto ca = a.pin_read_chunk(page, splat::ColAll, storage::PinHint::Streaming);
        const auto cb = b.pin_read_chunk(page, splat::ColAll, storage::PinHint::Streaming);
        for (size_t r = 0; r < ca.count(); ++r) {
            for (size_t attr = 0; attr < a.attribute_count(); ++attr) {
                if (std::bit_cast<uint32_t>(ca.attribute(r, attr)) != std::bit_cast<uint32_t>(cb.attribute(r, attr))) {
                    throw std::runtime_error(
                        std::string(label) + ": non-deterministic float bit mismatch at row " +
                        std::to_string(ca.start_row() + r) + " attr " + std::to_string(attr)
                    );
                }
            }
        }
    }
}

CloudMoments compute_cloud_moments(const splat::Splat& cloud) {
    CloudMoments m;
    double total_w = 0.0;
    double sh_sq_sum = 0.0;
    size_t sh_terms = 0;
    std::vector<Eigen::Vector3d> centers;
    std::vector<double> weights;
    std::vector<double> local_traces;
    centers.reserve(cloud.size());
    weights.reserve(cloud.size());
    local_traces.reserve(cloud.size());

    for (size_t i = 0; i < cloud.size(); ++i) {
        const auto g = cloud.get(i);
        const double w = std::max(1e-12, static_cast<double>(g.area()) * static_cast<double>(g.opacity));
        const Eigen::Vector3d pos = g.mean.cast<double>();
        total_w += w;
        m.centroid += w * pos;
        m.mean_dc += w * Eigen::Vector3d(g.sh[0], g.sh[1], g.sh[2]);
        for (size_t k = 3; k < g.sh.size(); ++k) {
            const double v = static_cast<double>(g.sh[k]);
            sh_sq_sum += w * v * v;
        }
        sh_terms = g.sh.size() > 3 ? (g.sh.size() - 3) : 0;
        centers.push_back(pos);
        weights.push_back(w);
        // Gaussian::covariance uses linear scale on diagonal; also track squared extent consistently.
        local_traces.push_back(static_cast<double>(g.covariance().trace()));
    }
    if (total_w > 0.0) {
        m.centroid /= total_w;
        m.mean_dc /= total_w;
        if (sh_terms > 0) {
            m.sh_rest_rms = std::sqrt(sh_sq_sum / (total_w * static_cast<double>(sh_terms)));
        }
        for (size_t i = 0; i < centers.size(); ++i) {
            const double nw = weights[i] / total_w;
            m.cov_trace += nw * (local_traces[i] + (centers[i] - m.centroid).squaredNorm());
        }
    }
    return m;
}

splat::Splat make_sh3_multi_cluster_fixture() {
    constexpr size_t COUNT = 10000;
    splat::Splat cloud(COUNT, 3);
    uint32_t rng = 0xC0FFEE42u;
    auto next_u01 = [&]() -> float {
        rng = rng * 1664525u + 1013904223u;
        return static_cast<float>(rng >> 8) * (1.0f / 16777216.0f);
    };
    for (size_t i = 0; i < COUNT; ++i) {
        const bool right = i >= (COUNT / 2);
        const size_t j = right ? (i - COUNT / 2) : i;
        const float gx = static_cast<float>(j % 20) * 0.12f;
        const float gy = static_cast<float>((j / 20) % 20) * 0.12f;
        const float gz = static_cast<float>(j / 400) * 0.12f;
        const Eigen::Vector3f jitter(
            (next_u01() - 0.5f) * 0.04f, (next_u01() - 0.5f) * 0.04f, (next_u01() - 0.5f) * 0.04f
        );
        auto g = cloud.get(i);
        g.mean = (right ? Eigen::Vector3f(25.0f, -4.0f, 2.0f) : Eigen::Vector3f(-25.0f, 3.0f, -1.5f)) +
                 Eigen::Vector3f(gx, gy, gz) + jitter;
        g.scale = { 0.045f + 0.02f * next_u01(), 0.030f + 0.015f * next_u01(), 0.020f + 0.015f * next_u01() };
        g.rotation = Eigen::Quaternionf(
            Eigen::AngleAxisf(next_u01() * 3.1415926f, Eigen::Vector3f(0.3f + next_u01(), -0.6f, 0.5f).normalized())
        );
        g.opacity = 0.55f + 0.40f * next_u01();
        g.sh[0] = (right ? 0.65f : 0.20f) + 0.05f * gx;
        g.sh[1] = (right ? 0.25f : 0.60f) + 0.04f * gy;
        g.sh[2] = 0.35f + 0.03f * gz;
        for (size_t k = 3; k < g.sh.size(); ++k) {
            g.sh[k] = static_cast<float>(std::sin(static_cast<double>(i * 7 + k * 13) * 0.037)) * 0.08f;
        }
        cloud.set(i, g);
    }
    return cloud;
}

splat::Splat make_numerical_stress_fixture() {
    constexpr size_t COUNT = 2560;
    splat::Splat cloud(COUNT, 3);
    uint32_t rng = 0x5150BEEFu;
    auto next_u01 = [&]() -> float {
        rng = rng * 1664525u + 1013904223u;
        return static_cast<float>(rng >> 8) * (1.0f / 16777216.0f);
    };
    for (size_t i = 0; i < COUNT; ++i) {
        auto g = cloud.get(i);
        // Large UTM world coordinates (~5e5, 4e6) with local grid spacing.
        const float lx = static_cast<float>(i % 32) * 0.12f + (next_u01() - 0.5f) * 0.02f;
        const float ly = static_cast<float>((i / 32) % 16) * 0.12f + (next_u01() - 0.5f) * 0.02f;
        const float lz = static_cast<float>(i / 512) * 0.12f + (next_u01() - 0.5f) * 0.02f;
        g.mean = { 500000.0f + lx, 4000000.0f + ly, 125.0f + lz };

        switch (i % 5) {
        case 0: // Coplanar/micro-tilted oblique 1e-5 pancakes
            g.scale = { 1.8f, 1.5f, 1e-5f };
            break;
        case 1: // Crossed oblique needles
            g.scale = { 3.5f, 1e-5f, 1e-5f };
            break;
        case 2: // Sub-picometer tiny scales
            g.scale = { 1e-20f, 1e-18f, 1e-20f };
            break;
        case 3: // Regular surfels
            g.scale = { 0.08f, 0.06f, 1e-4f };
            break;
        default: // High aspect ratio anisotropic ellipsoids
            g.scale = { 0.5f, 0.05f, 1e-5f };
            break;
        }
        Eigen::Quaternionf q(
            Eigen::AngleAxisf(0.35f + 0.002f * static_cast<float>(i % 17), Eigen::Vector3f(1.0f, -2.0f, 1.5f).normalized())
        );
        // Deliberately unnormalized quaternions (including 0.65x, 1.35x, and near-overflow).
        const float q_mult = (i % 11 == 0) ? 0.65f : ((i % 13 == 0) ? 1.35f : ((i % 97 == 0) ? 1e16f : 1.0f));
        g.rotation.coeffs() = q.coeffs() * q_mult;
        g.opacity = 0.5f + 0.45f * next_u01();
        for (size_t k = 0; k < g.sh.size(); ++k) {
            g.sh[k] = static_cast<float>(std::cos(static_cast<double>(i + k) * 0.11)) * 0.2f;
        }
        cloud.set(i, g);
    }
    return cloud;
}

splat::Splat make_duplicate_clump_fixture(size_t count) {
    // 50% bit-identical duplicates + 40% 1e-6 micro-jittered clump points + 10% external observers.
    const size_t exact_end = count / 2;
    const size_t jitter_end = (count * 9) / 10;
    splat::Splat cloud(count, 0);
    uint32_t rng = 0x778899AAu;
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
            if (i < exact_end) {
                xs[local] = 1.25f;
                ys[local] = -0.75f;
                zs[local] = 0.50f;
            } else if (i < jitter_end) {
                xs[local] = 1.25f + (next_u01() - 0.5f) * 1e-6f;
                ys[local] = -0.75f + (next_u01() - 0.5f) * 1e-6f;
                zs[local] = 0.50f + (next_u01() - 0.5f) * 1e-6f;
            } else {
                const size_t e = i - jitter_end;
                xs[local] = 2.25f + static_cast<float>(e % 25) * 0.04f;
                ys[local] = -0.75f + static_cast<float>((e / 25) % 20) * 0.04f;
                zs[local] = 0.50f + static_cast<float>(e / 500) * 0.04f;
            }
            sxs[local] = 0.03f;
            sys[local] = 0.03f;
            szs[local] = 0.03f;
            qxs[local] = 0.0f;
            qys[local] = 0.0f;
            qzs[local] = 0.0f;
            qws[local] = 1.0f;
            alphas[local] = 0.8f;
            rs[local] = 0.4f;
            gs[local] = 0.5f;
            bs[local] = 0.6f;
        }
    }
    return cloud;
}

splat::Splat make_waveops_boundary_fixture(size_t count) {
    // Non-multiple-of-1024 and non-multiple-of-4 count with mixed-sign X, strictly negative Y, and strictly positive Z
    // to exercise WaveOps scan_block (including multi-wave spine1 > Wave4), 8-bit radix_scatter partial tiles, and
    // lod_morton sortable_u32 AABB reduction across all sign regimes.
    splat::Splat cloud(count, 0);
    uint32_t rng = 0x9E3779B9u ^ static_cast<uint32_t>(count);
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
            // Scramble row emission order so radix sort must permute across all 18+ tiles and 256 digit buckets.
            const size_t perm = ((chunk.start_row() + local) * 7919u + 104729u) % count;
            const float gx = static_cast<float>(perm % 32) * 2.5f - 40.0f;
            const float gy = -12.0f + static_cast<float>((perm / 32) % 32) * 0.35f;
            const float gz = 100.0f + static_cast<float>(perm / 1024) * 1.1f;
            xs[local] = gx + (next_u01() - 0.5f) * 0.08f;
            ys[local] = gy - next_u01() * 0.05f;
            zs[local] = gz + (next_u01() - 0.5f) * 0.08f;
            sxs[local] = 0.06f + 0.02f * next_u01();
            sys[local] = 0.05f + 0.02f * next_u01();
            szs[local] = 0.04f + 0.02f * next_u01();
            qxs[local] = 0.0f;
            qys[local] = 0.0f;
            qzs[local] = 0.0f;
            qws[local] = 1.0f;
            alphas[local] = 0.65f + 0.30f * next_u01();
            rs[local] = 0.15f + 0.7f * (static_cast<float>(perm % 32) / 31.0f);
            gs[local] = 0.20f + 0.6f * (static_cast<float>((perm / 32) % 32) / 31.0f);
            bs[local] = 0.25f + 0.5f * next_u01();
        }
    }
    return cloud;
}

void run_gpu_lod_contracts(const std::vector<gpu::DeviceInfo>& all_devices, uint32_t primary_selected, bool explicit_gpu) {
    const auto base_fixture = make_sh3_multi_cluster_fixture();
    const auto stress_fixture = make_numerical_stress_fixture();
    const auto clump_fixture_50k = make_duplicate_clump_fixture(50000);
    const auto clump_fixture_sw = make_duplicate_clump_fixture(12000);
    const auto waveops_17413 = make_waveops_boundary_fixture(17413);
    const auto waveops_2051 = make_waveops_boundary_fixture(2051);
    const auto cpu_waveops_17413 = splat::lod::generate_single_lod(
        waveops_17413, 13000, splat::block::SplitNormal::None, splat::lod::BackendType::Cpu
    );
    const auto cpu_waveops_2051 = splat::lod::generate_single_lod(
        waveops_2051, 1500, splat::block::SplitNormal::None, splat::lod::BackendType::Cpu
    );
    const auto cpu_m17413 = compute_cloud_moments(cpu_waveops_17413);
    const auto cpu_m2051 = compute_cloud_moments(cpu_waveops_2051);

    // Levels 1 and 2 stay > MIN_REDUCE_SIZE (2,000) per 5,000-row block so 3 consecutive GPU reductions run in-place,
    // while Level 4 (0.001) verifies MIN_REDUCE_SIZE chunk-sharing parity with CPU.
    constexpr std::array<splat::lod::SplatLevelParameters, 5> hierarchy_levels {
        splat::lod::SplatLevelParameters { 1.0f, 1.0f },
        splat::lod::SplatLevelParameters { 0.6f, 1.02f },
        splat::lod::SplatLevelParameters { 0.42f, 1.04f },
        splat::lod::SplatLevelParameters { 0.01f, 1.06f },
        splat::lod::SplatLevelParameters { 0.001f, 1.08f },
    };

    // CPU reference oracles (FP64), including 0.01 (100x -> 100) and 0.001 (1000x -> 10) reductions.
    const auto cpu_single_2500 = splat::lod::generate_single_lod(
        base_fixture, 2500, splat::block::SplitNormal::None, splat::lod::BackendType::Cpu
    );
    const auto cpu_single_100 = splat::lod::generate_single_lod(
        base_fixture, 100, splat::block::SplitNormal::None, splat::lod::BackendType::Cpu
    );
    const auto cpu_single_10 = splat::lod::generate_single_lod(
        base_fixture, 10, splat::block::SplitNormal::None, splat::lod::BackendType::Cpu
    );
    const auto cpu_blocked = splat::lod::generate_blocked_lod(
        base_fixture, hierarchy_levels, 0.5f, splat::block::SplitNormal::None, true, splat::lod::BackendType::Cpu
    );
    const auto cpu_m2500 = compute_cloud_moments(cpu_single_2500);
    const auto cpu_m100 = compute_cloud_moments(cpu_single_100);
    const auto cpu_m10 = compute_cloud_moments(cpu_single_10);

    struct CrossApiRecord {
        uint32_t vendor_id;
        uint32_t device_id;
        gpu::ApiType api;
        std::string name;
        splat::Splat single_2500;
        splat::lod::BlockedSplat blocked;
    };
    std::vector<CrossApiRecord> cross_api_records;

    for (const auto& dev_info : all_devices) {
        if (explicit_gpu && dev_info.index != primary_selected) {
            continue;
        }
        gpu::select_device(dev_info.index);
        const gpu::ComputeDevice dev;
        const size_t alloc_before = dev.allocation_bytes();
        const std::string tag = "[" + dev_info.name +
                                (dev_info.api == gpu::ApiType::D3D12 ? " D3D12" : " Vulkan") + "]";

        // 1. Multi-cluster SH3 AutoLod (4x, 100x, and 1000x) + run-to-run & 8MB-vs-unlimited bitwise determinism.
        const auto gpu_2500_a = splat::lod::generate_single_lod(
            base_fixture, 2500, splat::block::SplitNormal::None, splat::lod::BackendType::Gpu
        );
        splat::Splat gpu_2500_b;
        {
            storage::ScopedCacheScope tight_scope(
                storage::TieredCacheConfig { .memory_limit_bytes = 8ULL * 1024ULL * 1024ULL, .cache_dir = {} }
            );
            gpu_2500_b = splat::lod::generate_single_lod(
                base_fixture, 2500, splat::block::SplitNormal::None, splat::lod::BackendType::Gpu
            );
        }
        const auto gpu_100 = splat::lod::generate_single_lod(
            base_fixture, 100, splat::block::SplitNormal::None, splat::lod::BackendType::Gpu
        );
        const auto gpu_10 = splat::lod::generate_single_lod(
            base_fixture, 10, splat::block::SplitNormal::None, splat::lod::BackendType::Gpu
        );

        if (gpu_2500_a.size() != 2500 || gpu_100.size() != 100 || gpu_10.size() != 10) {
            throw std::runtime_error(
                tag + ": GPU AutoLod did not land on exact target_count (got " + std::to_string(gpu_2500_a.size()) +
                ", " + std::to_string(gpu_100.size()) + ", " + std::to_string(gpu_10.size()) + ")"
            );
        }
        validate_gpu_lod_splat(gpu_2500_a, tag.c_str());
        validate_gpu_lod_splat(gpu_100, tag.c_str());
        validate_gpu_lod_splat(gpu_10, tag.c_str());
        assert_bitwise_equal_lod_splat(
            gpu_2500_a, gpu_2500_b, (tag + " AutoLod repeatability / 8MB vs unlimited").c_str()
        );

        const auto gpu_m2500 = compute_cloud_moments(gpu_2500_a);
        const auto gpu_m100 = compute_cloud_moments(gpu_100);
        const auto gpu_m10 = compute_cloud_moments(gpu_10);
        if ((gpu_m2500.centroid - cpu_m2500.centroid).norm() > 0.15 ||
            (gpu_m2500.mean_dc - cpu_m2500.mean_dc).norm() > 0.03 ||
            std::abs(gpu_m2500.sh_rest_rms - cpu_m2500.sh_rest_rms) > 0.015 ||
            std::abs(gpu_m2500.cov_trace - cpu_m2500.cov_trace) > 0.10 * (1.0 + cpu_m2500.cov_trace)) {
            throw std::runtime_error(tag + ": GPU AutoLod (2500) moments diverged from CPU FP64 reference");
        }
        if ((gpu_m100.centroid - cpu_m100.centroid).norm() > 0.5 ||
            (gpu_m100.mean_dc - cpu_m100.mean_dc).norm() > 0.06 ||
            std::abs(gpu_m100.cov_trace - cpu_m100.cov_trace) > 0.20 * (1.0 + cpu_m100.cov_trace)) {
            throw std::runtime_error(tag + ": GPU AutoLod (100, 100x) moments diverged from CPU FP64 reference");
        }
        if ((gpu_m10.centroid - cpu_m10.centroid).norm() > 2.5 ||
            (gpu_m10.mean_dc - cpu_m10.mean_dc).norm() > 0.12) {
            throw std::runtime_error(tag + ": GPU AutoLod (10, 1000x) moments diverged from CPU FP64 reference");
        }

        // 2. Multi-level AutoChunkLod (1.0 -> 0.6 -> 0.42 -> 0.01 -> 0.001) + run-to-run bitwise determinism.
        const auto gpu_blocked_a = splat::lod::generate_blocked_lod(
            base_fixture, hierarchy_levels, 0.5f, splat::block::SplitNormal::None, true, splat::lod::BackendType::Gpu
        );
        const auto gpu_blocked_b = splat::lod::generate_blocked_lod(
            base_fixture, hierarchy_levels, 0.5f, splat::block::SplitNormal::None, true, splat::lod::BackendType::Gpu
        );
        if (gpu_blocked_a.blocks.size() != cpu_blocked.blocks.size() || gpu_blocked_a.blocks.size() != 2) {
            throw std::runtime_error(tag + ": GPU AutoChunkLod block count mismatch");
        }
        for (size_t b = 0; b < gpu_blocked_a.blocks.size(); ++b) {
            const size_t base_n = gpu_blocked_a.splats[gpu_blocked_a.blocks[b].references[0]].size();
            size_t prev_expected = base_n;
            for (size_t lv = 0; lv < hierarchy_levels.size(); ++lv) {
                const auto& ga = gpu_blocked_a.splats[gpu_blocked_a.blocks[b].references[lv]];
                const auto& gb = gpu_blocked_b.splats[gpu_blocked_b.blocks[b].references[lv]];
                const auto& ca = cpu_blocked.splats[cpu_blocked.blocks[b].references[lv]];
                validate_gpu_lod_splat(ga, tag.c_str());
                assert_bitwise_equal_lod_splat(ga, gb, (tag + " AutoChunkLod repeatability").c_str());
                const size_t raw_target = std::max<size_t>(
                    static_cast<size_t>(std::floor(static_cast<double>(base_n) * hierarchy_levels[lv].precision)), 1
                );
                const size_t expected_target =
                    (lv == 0) ? base_n : ((prev_expected > 2000 && raw_target < prev_expected) ? raw_target : prev_expected);
                prev_expected = expected_target;
                if (ga.size() != expected_target || ga.size() != ca.size()) {
                    throw std::runtime_error(
                        tag + ": GPU AutoChunkLod level " + std::to_string(lv) + " missed exact target_count (" +
                        std::to_string(ga.size()) + " vs " + std::to_string(expected_target) + ")"
                    );
                }
                const auto mg = compute_cloud_moments(ga);
                const auto mc = compute_cloud_moments(ca);
                if ((mg.centroid - mc.centroid).norm() > 0.45 || (mg.mean_dc - mc.mean_dc).norm() > 0.08) {
                    throw std::runtime_error(
                        tag + ": GPU AutoChunkLod block " + std::to_string(b) + " level " + std::to_string(lv) +
                        " centroid/color diverged from CPU reference"
                    );
                }
            }
        }

        // 3. Extreme numerical stress (UTM 4e6, 1e-5 coplanar pancakes, 1e-20 scales, unnormalized quaternions).
        const auto stress_out = splat::lod::generate_single_lod(
            stress_fixture, 640, splat::block::SplitNormal::None, splat::lod::BackendType::Gpu
        );
        if (stress_out.empty() || stress_out.size() > 640) {
            throw std::runtime_error(tag + ": numerical stress LOD failed to reduce to target bound");
        }
        validate_gpu_lod_splat(stress_out, (tag + " numerical stress").c_str());

        // Also test homogeneous 1e15f huge scales on GPU.
        {
            splat::Splat huge(2100, 0);
            for (size_t i = 0; i < huge.size(); ++i) {
                huge.set_mean(i, { static_cast<float>(i % 50) * 1e14f, static_cast<float>(i / 50) * 1e14f, 0.0f });
                huge.set_scale(i, { 1e15f, 1e15f, 1e15f });
                huge.set_opacity(i, 0.8f);
            }
            const auto huge_out = splat::lod::generate_single_lod(
                std::move(huge), 900, splat::block::SplitNormal::None, splat::lod::BackendType::Gpu
            );
            validate_gpu_lod_splat(huge_out, (tag + " 1e15f scale stress").c_str());
        }

        // 3b. WaveOps multi-tile & non-multiple-of-1024/non-multiple-of-4 scan_block, radix_scatter, and lod_morton
        // boundary checks (17413 = 17*1024 + 5 -> 18 tiles, 4608 hist items -> 5 spine1 items > Wave4;
        // 2051 = 2*1024 + 3 -> partial sub-4-element tail thread).
        const auto gpu_w17413_a = splat::lod::generate_single_lod(
            waveops_17413, 13000, splat::block::SplitNormal::None, splat::lod::BackendType::Gpu
        );
        const auto gpu_w17413_b = splat::lod::generate_single_lod(
            waveops_17413, 13000, splat::block::SplitNormal::None, splat::lod::BackendType::Gpu
        );
        const auto gpu_w2051 = splat::lod::generate_single_lod(
            waveops_2051, 1500, splat::block::SplitNormal::None, splat::lod::BackendType::Gpu
        );
        if (gpu_w17413_a.size() != 13000 || gpu_w2051.size() != 1500) {
            throw std::runtime_error(tag + ": WaveOps boundary LOD missed exact target_count");
        }
        validate_gpu_lod_splat(gpu_w17413_a, (tag + " WaveOps 17413").c_str());
        validate_gpu_lod_splat(gpu_w2051, (tag + " WaveOps 2051").c_str());
        assert_bitwise_equal_lod_splat(gpu_w17413_a, gpu_w17413_b, (tag + " WaveOps 17413 repeatability").c_str());
        const auto gpu_m17413 = compute_cloud_moments(gpu_w17413_a);
        const auto gpu_m2051 = compute_cloud_moments(gpu_w2051);
        if ((gpu_m17413.centroid - cpu_m17413.centroid).norm() > 0.25 ||
            (gpu_m17413.mean_dc - cpu_m17413.mean_dc).norm() > 0.03 ||
            (gpu_m2051.centroid - cpu_m2051.centroid).norm() > 0.35 ||
            (gpu_m2051.mean_dc - cpu_m2051.mean_dc).norm() > 0.03) {
            throw std::runtime_error(tag + ": WaveOps boundary LOD moments diverged from CPU FP64 reference");
        }

        // 4. 50,000 duplicate + 1e-6 micro-jittered clump TDR-immunity benchmark (< 5000 ms on physical GPUs;
        // scaled to 12,000 rows on software/virtualized CI adapters like WARP/lavapipe/paravirtual GPUs).
        const auto adapter_name_lower = utility::lower(dev_info.name);
        const bool is_software_or_virtual_adapter =
            dev_info.vendor_id == 0x1414 || adapter_name_lower.find("basic render") != std::string::npos ||
            adapter_name_lower.find("warp") != std::string::npos ||
            adapter_name_lower.find("llvmpipe") != std::string::npos ||
            adapter_name_lower.find("lavapipe") != std::string::npos ||
            adapter_name_lower.find("paravirtual") != std::string::npos ||
            adapter_name_lower.find("virtio") != std::string::npos ||
            adapter_name_lower.find("virtual") != std::string::npos;
        const auto& active_clump = is_software_or_virtual_adapter ? clump_fixture_sw : clump_fixture_50k;
        const size_t clump_target = active_clump.size() / 5;
        const auto t0 = std::chrono::steady_clock::now();
        const auto clump_out = splat::lod::generate_single_lod(
            active_clump, clump_target, splat::block::SplitNormal::None, splat::lod::BackendType::Gpu
        );
        const double clump_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        if (clump_out.size() != clump_target) {
            throw std::runtime_error(
                tag + ": duplicate clump failed to collapse to exact target " + std::to_string(clump_target) +
                " (got " + std::to_string(clump_out.size()) + ")"
            );
        }
        validate_gpu_lod_splat(clump_out, (tag + " duplicate clump").c_str());
        const double max_allowed_ms = is_software_or_virtual_adapter ? 15000.0 : 5000.0;
        if (clump_ms > max_allowed_ms) {
            throw std::runtime_error(
                tag + ": duplicate clump reduction took " + std::to_string(clump_ms) + " ms (exceeded " +
                std::to_string(max_allowed_ms) + " ms budget)"
            );
        }

        if (dev.allocation_bytes() != alloc_before) {
            throw std::runtime_error(tag + ": GpuLodSession leaked device buffer allocations");
        }

        std::cout << "GPU LOD contracts passed on " << tag << " (" << active_clump.size() << " clump: " << clump_ms
                  << " ms)\n";
        cross_api_records.push_back(
            CrossApiRecord {
                .vendor_id = dev_info.vendor_id,
                .device_id = dev_info.device_id,
                .api = dev_info.api,
                .name = dev_info.name,
                .single_2500 = gpu_2500_a,
                .blocked = gpu_blocked_a,
            }
        );
    }

    // Cross-API parity check across D3D12 vs Vulkan on matching physical hardware adapters.
    for (size_t i = 0; i < cross_api_records.size(); ++i) {
        for (size_t j = i + 1; j < cross_api_records.size(); ++j) {
            const auto& a = cross_api_records[i];
            const auto& b = cross_api_records[j];
            if (a.vendor_id == b.vendor_id && a.device_id == b.device_id && a.api != b.api) {
                if (a.single_2500.size() != b.single_2500.size()) {
                    throw std::runtime_error("D3D12 vs Vulkan AutoLod output count mismatch on same GPU");
                }
                const auto ma = compute_cloud_moments(a.single_2500);
                const auto mb = compute_cloud_moments(b.single_2500);
                if ((ma.centroid - mb.centroid).norm() > 1e-3 || (ma.mean_dc - mb.mean_dc).norm() > 1e-3 ||
                    std::abs(ma.cov_trace - mb.cov_trace) > 1e-3 * (1.0 + ma.cov_trace)) {
                    throw std::runtime_error("D3D12 vs Vulkan AutoLod moments diverged on same GPU");
                }
                for (size_t blk = 0; blk < a.blocked.blocks.size(); ++blk) {
                    for (size_t lv = 0; lv < a.blocked.blocks[blk].references.size(); ++lv) {
                        const auto& sa = a.blocked.splats[a.blocked.blocks[blk].references[lv]];
                        const auto& sb = b.blocked.splats[b.blocked.blocks[blk].references[lv]];
                        if (sa.size() != sb.size()) {
                            throw std::runtime_error("D3D12 vs Vulkan AutoChunkLod count mismatch on same GPU");
                        }
                    }
                }
            }
        }
    }

    gpu::select_device(primary_selected);
}
} // namespace
int main(int argc, char** argv) {
    gpu::DeviceGuard device_guard;
    try {
        uint32_t selected = 0;
        bool explicit_gpu = false;
        bool large_tests = false;
        for (int32_t i = 1; i < argc; ++i) {
            const std::string_view argument(argv[i]);
            if (argument == "--large") {
                large_tests = true;
            } else if (argument == "--gpu" && i + 1 < argc) {
                explicit_gpu = true;
                const std::string_view value(argv[++i]);
                const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), selected);
                if (error != std::errc {} || end != value.data() + value.size()) {
                    throw std::runtime_error("Expected a nonnegative GPU device index after --gpu");
                }
            } else {
                throw std::runtime_error("Usage: splat_transform_gpu_tests [--large] [--gpu INDEX]");
            }
        }
        gpu::select_device(selected);
        for (uint32_t degree : { 1u, 2u, 3u, 4u }) {
            emeans_assignment_tiles(degree);
            emeans_device_updates(degree);
        }
        const auto devices = gpu::enumerate_devices();
        if (devices.empty()) {
            throw std::runtime_error("GPU tests require an available compute device");
        }
        bool seen_vulkan = false;
        for (size_t i = 0; i < devices.size(); ++i) {
            const auto& device = devices[i];
            const bool valid_api = device.api == gpu::ApiType::Vulkan || device.api == gpu::ApiType::D3D12;
            if (device.index != i || !valid_api || device.api_version == 0 ||
                device.name.empty() || device.uuid.empty()) {
                throw std::runtime_error("GPU enumeration returned incomplete metadata or non-global indices");
            }
            if (device.api == gpu::ApiType::Vulkan) {
                seen_vulkan = true;
            } else if (device.api == gpu::ApiType::D3D12 && seen_vulkan) {
                throw std::runtime_error("D3D12 adapters must be enumerated before Vulkan adapters");
            }
        }
        {
            splat::Splat points(3, 0);
            for (size_t i = 0; i < points.size(); ++i) {
                points.set_mean(i, { static_cast<float>(i) * 0.25f - 0.25f, 0.1f, -0.1f });
                points.set_scale(i, { 0.18f, 0.07f, 0.11f });
                points.set_opacity(i, 0.8f);
                points.set_rotation(
                    i, Eigen::Quaternionf(
                           Eigen::AngleAxisf(0.6f + static_cast<float>(i) * 0.3f, Eigen::Vector3f(1, 2, 3).normalized())
                       )
                );
            }
            const Eigen::AlignedBox3f bounds(Eigen::Vector3f::Constant(-1), Eigen::Vector3f::Ones());
            const auto prepared = voxel::prepare(points);
            const auto cpu = voxel::cpu_backend()->voxelize(prepared, bounds, 0.125f, 0.2f);
            const auto gpu = voxel::gpu_backend()->voxelize(prepared, bounds, 0.125f, 0.2f);
            for (size_t i = 0; i < points.size(); ++i) {
                auto q = points.rotation(i);
                q.coeffs() *= -1;
                points.set_rotation(i, q);
            }
            const auto opposite = voxel::prepare(points);
            if (cpu.masks != voxel::cpu_backend()->voxelize(opposite, bounds, 0.125f, 0.2f).masks ||
                gpu.masks != voxel::gpu_backend()->voxelize(opposite, bounds, 0.125f, 0.2f).masks) {
                throw std::runtime_error("Quaternion sign changed CPU or GPU voxel occupancy");
            }
        }
        {
            splat::Splat points(512, 0);
            {
                auto chunk = points.pin_write_chunk(0, splat::ColGeometry, true);
                const auto x = chunk.x(), y = chunk.y(), z = chunk.z(), alpha = chunk.alpha();
                const auto sx = chunk.scale_x(), sy = chunk.scale_y(), sz = chunk.scale_z();
                const auto qx = chunk.quat_x(), qy = chunk.quat_y(), qz = chunk.quat_z(), qw = chunk.quat_w();
                for (size_t i = 0; i < chunk.count(); ++i) {
                    x[i] = static_cast<float>(i) * 1.6f + 0.05f;
                    y[i] = 0.05f;
                    z[i] = 0.05f;
                    sx[i] = 0.02f;
                    sy[i] = 0.02f;
                    sz[i] = 0.02f;
                    qx[i] = 0.0f;
                    qy[i] = 0.0f;
                    qz[i] = 0.0f;
                    qw[i] = 1.0f;
                    alpha[i] = 0.9f;
                }
            }
            const auto grid = voxel::gpu_backend()->voxelize(
                voxel::prepare(points),
                Eigen::AlignedBox3f(Eigen::Vector3f::Zero(), Eigen::Vector3f(512 * 1.6f, 0.4f, 0.4f)), 0.1f, 0.2f
            );
            if (grid.voxel_count() != points.size()) {
                throw std::runtime_error("Scene-wide voxel dispatch changed isolated Gaussian occupancy");
            }
            for (size_t i = 0; i < points.size(); ++i) {
                if (!grid.get({ static_cast<int32_t>(i * 16), 0, 0 })) {
                    throw std::runtime_error("Scene-wide voxel dispatch lost a batch after the old 256-batch boundary");
                }
            }
        }
        {
            // More than 4096 candidates across many bins exercises parallel
            // sorting. Interleaved point order must still produce one occupied
            // voxel in every isolated bin, including the final partial chunk.
            constexpr size_t bins = 257, copies = 32;
            splat::Splat points(bins * copies, 0);
            {
                auto chunk = points.pin_write_chunk(0, splat::ColGeometry, true);
                const auto x = chunk.x(), y = chunk.y(), z = chunk.z(), alpha = chunk.alpha();
                const auto sx = chunk.scale_x(), sy = chunk.scale_y(), sz = chunk.scale_z();
                const auto qx = chunk.quat_x(), qy = chunk.quat_y(), qz = chunk.quat_z(), qw = chunk.quat_w();
                for (size_t i = 0; i < chunk.count(); ++i) {
                    x[i] = static_cast<float>(i % bins) * 1.6f + 0.05f;
                    y[i] = 0.05f;
                    z[i] = 0.05f;
                    sx[i] = 0.005f;
                    sy[i] = 0.005f;
                    sz[i] = 0.005f;
                    qx[i] = 0.0f;
                    qy[i] = 0.0f;
                    qz[i] = 0.0f;
                    qw[i] = 1.0f;
                    alpha[i] = 0.02f;
                }
            }
            const auto prepared = voxel::prepare(points);
            const auto backend = voxel::gpu_backend();
            for (size_t repeat = 0; repeat < 2; ++repeat) {
                const auto grid = backend->voxelize(
                    prepared, Eigen::AlignedBox3f(Eigen::Vector3f::Zero(), Eigen::Vector3f(bins * 1.6f, 0.4f, 0.4f)),
                    0.1f, 0.2f
                );
                if (grid.voxel_count() != bins) {
                    throw std::runtime_error("Parallel candidate sorting changed voxel occupancy");
                }
                for (size_t bin = 0; bin < bins; ++bin) {
                    if (!grid.get({ static_cast<int32_t>(bin * 16), 0, 0 })) {
                        throw std::runtime_error("Parallel candidate sorting lost a dense bin or tail");
                    }
                }
            }
        }
        for (uint32_t degree : { 1u, 2u, 3u, 4u }) {
            const auto columns = splat::SH_COUNTS[degree];
            Eigen::Matrix<float, Eigen::Dynamic, Eigen::Dynamic, Eigen::RowMajor> points(257, columns),
                centroids(129, columns);
            for (size_t c = 0; c < columns; ++c) {
                for (size_t k = 0; k < 129; ++k) {
                    centroids(k, c) = static_cast<float>(std::sin((k + 1) * (c + 3) * 0.173));
                }
                for (size_t row = 0; row < 257; ++row) {
                    points(row, c) = centroids(row % 129, c) + static_cast<float>(std::cos(row + c) * 0.003);
                }
            }
            const auto input = feature_splats(points, degree);
            spatial::ClusterSession session(spatial::FeatureView(input), static_cast<size_t>(centroids.rows()));
            const auto actual = session.assign(centroids);
            for (size_t row = 0; row < actual.size(); ++row) {
                double best = std::numeric_limits<double>::infinity();
                uint32_t expected = 0;
                for (uint32_t k = 0; k < 129; ++k) {
                    double distance = 0;
                    for (size_t c = 0; c < columns; ++c) {
                        const double delta = static_cast<double>(points(row, c)) - centroids(k, c);
                        distance += delta * delta;
                    }
                    if (distance < best) {
                        best = distance;
                        expected = k;
                    }
                }
                if (actual[row] != expected) {
                    double distance = 0;
                    for (size_t c = 0; c < columns; ++c) {
                        const double delta = static_cast<double>(points(row, c)) - centroids(actual[row], c);
                        distance += delta * delta;
                    }
                    if (distance - best > 2e-6 * columns) {
                        throw std::runtime_error(
                            "GPU clustering differs from scalar oracle: columns=" + std::to_string(columns) +
                            " row=" + std::to_string(row) + " excess=" + std::to_string(distance - best)
                        );
                    }
                }
            }
            spatial::ClusterSession batched(spatial::FeatureView(input), static_cast<size_t>(centroids.rows()), 128);
            std::vector<uint32_t> labels(actual.size(), std::numeric_limits<uint32_t>::max());
            size_t previous = 0, callbacks = 0;
            batched.assign(centroids, labels, [&](size_t ready) {
                if (ready <= previous || ready > labels.size() || ready - previous > 128 ||
                    !std::equal(labels.begin(), labels.begin() + ready, actual.begin()) ||
                    !std::all_of(labels.begin() + ready, labels.end(), [](auto label) {
                        return label == std::numeric_limits<uint32_t>::max();
                    })) {
                    throw std::runtime_error("Clustering callback exposed incomplete or unordered labels");
                }
                previous = ready;
                ++callbacks;
            });
            if (labels != actual || previous != labels.size() || callbacks != 3) {
                throw std::runtime_error("Clustering callbacks lost a partial final batch");
            }
            std::vector<uint32_t> reversed(actual.size());
            std::iota(reversed.rbegin(), reversed.rend(), 0);
            spatial::ClusterSession shared(spatial::FeatureView(input), 192, 128, reversed);
            std::vector<uint32_t> partial(140);
            std::vector<size_t> partial_ready;
            shared.assign(centroids, partial, [&](size_t ready) { partial_ready.push_back(ready); }, 79);
            if (partial_ready != std::vector<size_t> { 49, 140 }) {
                throw std::runtime_error("Clustering callback reported an incorrect prefix of the output slice");
            }
            for (size_t offset = 0; offset < partial.size(); ++offset) {
                if (partial[offset] != actual[reversed[79 + offset]]) {
                    throw std::runtime_error("Shared GPU assignment misread a shuffled batch across buffer boundaries");
                }
            }
            shared.assign(centroids.topRows(1), partial, {}, 79);
            if (!std::ranges::all_of(partial, [](auto label) { return label == 0; })) {
                throw std::runtime_error("Shared GPU assignment used inactive centroids");
            }
            batched.assign(centroids, partial);
            if (!std::equal(partial.begin(), partial.end(), actual.begin())) {
                throw std::runtime_error("Clustering misread the prefix when the start row was omitted");
            }
            bool interrupted = false;
            try {
                batched.assign(centroids, labels, [](size_t) { throw std::runtime_error("Consumer failed"); });
            } catch (const std::runtime_error& error) {
                interrupted = std::string_view(error.what()) == "Consumer failed";
            }
            if (!interrupted || batched.assign(centroids) != actual) {
                throw std::runtime_error("Clustering failed to drain and recover after a callback exception");
            }
        }
        {
            constexpr size_t ROWS = 200003, COLUMNS = 45, CENTROIDS = 129;
            Eigen::Matrix<float, Eigen::Dynamic, Eigen::Dynamic, Eigen::RowMajor> points(ROWS, COLUMNS),
                centroids(CENTROIDS, COLUMNS);
            for (size_t c = 0; c < COLUMNS; ++c) {
                for (size_t k = 0; k < CENTROIDS; ++k) {
                    centroids(k, c) = static_cast<float>(std::sin((k + 1) * (c + 3) * 0.173));
                }
                for (size_t row = 0; row < ROWS; ++row) {
                    points(row, c) = centroids(row % CENTROIDS, c);
                }
            }
            {
                const auto input = feature_splats(points, 3);
                spatial::ClusterSession session(spatial::FeatureView(input), CENTROIDS, 8192);
                auto rotating = centroids;
                for (size_t iteration = 0; iteration < 3; ++iteration) {
                    const auto labels = session.assign(rotating);
                    for (size_t row = 0; row < ROWS; ++row) {
                        if (labels[row] != (row % CENTROIDS + CENTROIDS - iteration) % CENTROIDS) {
                            throw std::runtime_error("Clustering lost a batch, tail, or centroid update");
                        }
                    }
                    const Eigen::RowVectorXf first = rotating.row(0);
                    for (size_t row = 1; row < CENTROIDS; ++row) {
                        rotating.row(row - 1) = rotating.row(row);
                    }
                    rotating.row(CENTROIDS - 1) = first;
                }
            }
        }
        std::vector<voxel::Gaussian> gaussians(2);
        gaussians[0].values = { 0.5f, 0.5f, 0.5f, 1, 1, 0, 0, 0, 0.1f, 0.1f, 0.1f, 0.2f, 0.2f, 0.2f, 0, 0 };
        gaussians[1].values = { 1.0f, 1.0f, 1.0f, 1, 1, 0, 0, 0, 0.1f, 0.1f, 0.1f, 0.2f, 0.2f, 0.2f, 0, 0 };
        voxel_session_lifetimes(gaussians.front());
        const auto candidates = voxel::VoxelSession().candidates(gaussians, { 0, 0, 0 }, 1, { 2, 2, 2 });
        if (candidates.counts[0] != 2 || candidates.indices.size() != 9) {
            throw std::runtime_error("GPU candidate count/scatter mismatch");
        }
        for (size_t i = 1; i < 8; ++i) {
            if (candidates.counts[i] != 1 || candidates.indices[candidates.offsets[i]] != 1) {
                throw std::runtime_error("GPU candidate range mismatch");
            }
        }
        if (large_tests) {
            emeans_assignment_tiles(3, true);
            {
                // Exercise first-iteration tile selection, cached recordings,
                // and an incomplete batch with exactly distinguishable centers.
                constexpr size_t rows = 1024 * 1024 + 3, count = 32768, columns = 45;
                splat::Splat input(rows, 3);
                Eigen::Matrix<float, Eigen::Dynamic, Eigen::Dynamic, Eigen::RowMajor> centroids(count, columns);
                for (size_t page = 0; page < input.page_count(); ++page) {
                    auto chunk = input.pin_write_chunk(page, splat::ColSH, true);
                    for (size_t local = 0; local < chunk.count(); ++local) {
                        const size_t row = chunk.start_row() + local;
                        const auto sh = chunk.sh_row(local);
                        for (size_t c = 0; c < columns; ++c) {
                            const float value = ((row % count) >> (c % 15)) & 1 ? 0.25f : -0.25f;
                            sh[(c % 15) * 3 + c / 15] = value;
                            if (row < count) {
                                centroids(row, c) = value;
                            }
                        }
                    }
                }
                spatial::ClusterSession session(spatial::FeatureView(input), count, 131072);
                for (size_t repeat = 0; repeat < 2; ++repeat) {
                    const auto labels = session.assign(centroids);
                    for (size_t row = 0; row < rows; ++row) {
                        const auto original = row % count;
                        const auto expected = repeat && original < 2 ? 1 - original : original;
                        if (labels[row] != expected) {
                            throw std::runtime_error(
                                "Tile selection changed labels or retained stale centroid bindings"
                            );
                        }
                    }
                    centroids.row(0).swap(centroids.row(1));
                }
                std::cout << "Large clustering tile selection and repeated assignment passed\n";
            }
            {
                voxel::VoxelSession session;
                std::vector<voxel::Gaussian> large(65535 * 128 + 1);
                large.back() = gaussians.front();
                const auto result = session.candidates(large, { 0, 0, 0 }, 1, { 2, 2, 2 });
                if (result.counts[0] != 1 || result.indices.size() != 1 || result.indices[0] != large.size() - 1) {
                    throw std::runtime_error("GPU multidimensional dispatch lost candidates");
                }
                std::cout << "Large candidate dispatch passed: " << large.size() << " gaussians\n";

                auto weak = gaussians.front();
                weak.values[3] = 0.06f;
                const std::array reference_points { weak, weak };
                const std::array<uint32_t, 2> reference_indices { 0, 1 };
                voxel::VoxelBatch batch { 0, 2, 1, 1, 1, 0.45f, 0.45f, 0.45f };
                const auto expected =
                    session.voxelize(reference_points, reference_indices, std::span(&batch, 1), 0.1f, 0.1f, 1);
                batch.index_count = 1;
                const auto single =
                    session.voxelize(reference_points, reference_indices, std::span(&batch, 1), 0.1f, 0.1f, 1);
                if (!(expected[0] & 1) || single[0] || single[1]) {
                    throw std::runtime_error("Density fixture must cross the cutoff only after both contributions");
                }
                large[large.size() - 2] = large.back() = weak;
                const std::array<uint32_t, 2> remapped { static_cast<uint32_t>(large.size() - 2),
                    static_cast<uint32_t>(large.size() - 1) };
                batch.index_count = 2;
                if (session.voxelize(large, remapped, std::span(&batch, 1), 0.1f, 0.1f, 1) != expected) {
                    throw std::runtime_error("Voxel input compaction lost global Gaussian indices");
                }
                // More than 128 MiB of packed Gaussian candidates, with the
                // two nonzero contributions on opposite sides of the split.
                std::vector<uint32_t> dense_indices(2 * 1024 * 1024 + 1);
                dense_indices.front() = remapped[0];
                dense_indices.back() = remapped[1];
                batch.index_count = static_cast<uint32_t>(dense_indices.size());
                if (session.voxelize(large, dense_indices, std::span(&batch, 1), 0.1f, 0.1f, 1) != expected) {
                    throw std::runtime_error("Voxel density changed across candidate chunks");
                }
                std::cout << "Large voxel compaction and density accumulation passed\n";
            }
            {
                voxel::VoxelSession session;
                const std::array<uint32_t, 1> indices { 0 };
                const voxel::VoxelBatch batch { 0, 1, 1, 1, 1, 0.45f, 0.45f, 0.45f };
                const auto expected = session.voxelize(gaussians, indices, std::span(&batch, 1), 0.1f, 0.1f, 1);
                std::vector<voxel::VoxelBatch> batches(65536, batch);
                const auto masks = session.voxelize(gaussians, indices, batches, 0.1f, 0.1f, 1);
                for (size_t i = 0; i < batches.size(); ++i) {
                    if (masks[i * 2] != expected[0] || masks[i * 2 + 1] != expected[1]) {
                        throw std::runtime_error("Voxel Z dispatch split lost a batch");
                    }
                }
                voxel::VoxelBatch padded { 0, 0, 65535, 1, 1, 0, 0, 0 };
                const auto empty =
                    session.voxelize(std::span<const voxel::Gaussian> {}, {}, std::span(&padded, 1), 1, 0, 65536);
                if (empty.size() != 65536 * 2 || empty[65535 * 2] || empty.back() ||
                    std::ranges::any_of(empty.begin(), empty.end() - 2, [](uint32_t word) {
                        return word != std::numeric_limits<uint32_t>::max();
                    })) {
                    throw std::runtime_error("Voxel X dispatch split lost its block offset or padding");
                }
                std::cout << "Large voxel X/Z workgroup splits passed\n";
            }
            {
                voxel::VoxelSession session;
                // The scatter output is 256 MiB even though both inputs fit
                // within Lavapipe's 128 MiB storage-buffer range.
                std::vector<voxel::Gaussian> overlapping(64);
                for (auto& gaussian : overlapping) {
                    gaussian.values = { 64, 64, 32, 1, 1, 0, 0, 0, 1, 1, 1, 64, 64, 32, 0, 0 };
                }
                const auto result = session.candidates(overlapping, { 0, 0, 0 }, 1, { 128, 128, 64 });
                if (result.indices.size() != 64 * 128 * 128 * 64) {
                    throw std::runtime_error("Chunked candidate scatter lost overlapping Gaussians");
                }
                for (size_t bin = 0; bin < result.counts.size(); ++bin) {
                    if (result.counts[bin] != 64 || result.offsets[bin] != bin * 64) {
                        throw std::runtime_error("Chunked candidate scatter changed bin offsets");
                    }
                    uint64_t seen = 0;
                    for (size_t i = result.offsets[bin]; i < static_cast<size_t>(result.offsets[bin]) + 64; ++i) {
                        if (result.indices[i] >= 64) {
                            throw std::runtime_error("Chunked candidate scatter returned an invalid index");
                        }
                        seen |= static_cast<uint64_t>(1) << result.indices[i];
                    }
                    if (seen != std::numeric_limits<uint64_t>::max()) {
                        throw std::runtime_error("Chunked candidate scatter duplicated or lost an index");
                    }
                }
                std::cout << "Large candidate scatter passed: 256 MiB of indices\n";
            }
            {
                voxel::VoxelSession session;
                voxel::Gaussian boundary;
                boundary.values = { 0.5f, 8192, 0.5f, 1, 1, 0, 0, 0, 1, 1, 1, 0.1f, 0.1f, 0.1f, 0, 0 };
                const auto result = session.candidates(std::span(&boundary, 1), { 0, 0, 0 }, 1, { 4096, 8193, 1 });
                const size_t first = 8191 * 4096, second = 8192 * 4096;
                if (result.indices != std::vector<uint32_t> { 0, 0 } || result.counts[first] != 1 ||
                    result.counts[second] != 1 || result.offsets[first] != 0 || result.offsets[second] != 1 ||
                    std::accumulate(result.counts.begin(), result.counts.end(), static_cast<uint64_t>(0)) != 2) {
                    throw std::runtime_error("Candidate bin window lost a boundary overlap");
                }
                std::cout << "Large candidate bin window passed\n";
            }
            {
                voxel::VoxelSession session;
                // Cross the 65535-workgroup X limit in expand, dilate, and compact.
                constexpr uint32_t BLOCKS = 1024 * 1024 * 512 / 64;
                std::vector<uint32_t> packed(static_cast<size_t>(65535 * 128 + 1) * 3);
                packed[packed.size() - 3] = BLOCKS - 1;
                packed.back() = 0x80000000;
                const auto masks = session.dilate_blocks(packed, { 1024, 1024, 512 }, { 1, 0, 0 });
                if (masks.size() != static_cast<size_t>(BLOCKS) * 2 || masks.back() != 0xc0000000 ||
                    std::ranges::any_of(masks.begin(), masks.end() - 1, [](uint32_t word) { return word != 0; })) {
                    throw std::runtime_error("GPU multidimensional dispatch lost dilation blocks");
                }
                std::cout << "Large expand/dilate/compact dispatch passed: " << BLOCKS << " blocks\n";
            }
            {
                // More than 128 MiB of dense grid, with occupancy crossing a
                // tile seam and the outer grid faces. Build an independent
                // sparse oracle instead of scanning a billion cells on CPU.
                const Eigen::Vector3i size { 1024, 1024, 1028 };
                const std::array points { Eigen::Vector3i { 0, 0, 0 }, Eigen::Vector3i { 1023, 1023, 1027 },
                    Eigen::Vector3i { 511, 511, 515 } };
                voxel::Grid input(size), expected(size);
                for (const auto point : points) {
                    input.set(point);
                    for (int32_t z = -1; z <= 1; ++z) {
                        for (int32_t y = -1; y <= 1; ++y) {
                            for (int32_t x = -1; x <= 1; ++x) {
                                expected.set({ point[0] + x, point[1] + y, point[2] + z });
                            }
                        }
                    }
                }
                const auto actual = voxel::gpu_backend()->dilate(input, { 1, 1, 1 });
                if (actual.voxel_count() != expected.voxel_count()) {
                    throw std::runtime_error("Tiled dilation changed occupancy at a seam");
                }
                for (auto index : expected.active_blocks()) {
                    if (actual.mask(index) != expected.mask(index)) {
                        throw std::runtime_error("Tiled dilation lost a halo or clipped a grid face");
                    }
                }
                std::cout << "Large tiled dilation and halo boundaries passed\n";
            }
        }
        for (int32_t dimension : { 12, 8, 16 }) {
            voxel::VoxelSession session;
            voxel::Grid grid({ dimension, dimension, dimension });
            grid.set({ 0, 0, 0 });
            grid.set({ 5, 5, 5 });
            const auto expected = reference_dilation(grid, { 1, 2, 1 });
            std::vector<uint32_t> packed;
            for (auto index : grid.active_blocks()) {
                const auto mask = grid.mask(index);
                packed.insert(packed.end(), { index, static_cast<uint32_t>(mask), static_cast<uint32_t>(mask >> 32) });
            }
            const auto actual = session.dilate_blocks(
                packed,
                { static_cast<uint32_t>(dimension), static_cast<uint32_t>(dimension),
                    static_cast<uint32_t>(dimension) },
                { 1, 2, 1 }
            );
            for (uint32_t i = 0; i < grid.block_count(); ++i) {
                if ((static_cast<uint64_t>(actual[i * 2]) | (static_cast<uint64_t>(actual[i * 2 + 1]) << 32)) !=
                    expected.mask(i)) {
                    throw std::runtime_error("GPU expand/dilate/compact mismatch");
                }
            }
        }
        voxel::Grid single({ 12, 12, 12 });
        single.set({ 5, 5, 5 });
        if (voxel::gpu_backend()->dilate(single, { 1, 2, 1 }).voxel_count() != 45) {
            throw std::runtime_error("Box dilation changed its kernel");
        }
        splat::Splat source(1, 0);
        for (int32_t a = 0; a < 3; ++a) {
            source.set_attribute(0, a, 0.8f);
            source.set_attribute(0, splat::ScaleX + a, 0.2f);
        }
        source.set_attribute(0, splat::QuatW, 1);
        source.set_attribute(0, splat::Alpha, 1);
        const auto prepared = voxel::prepare(source);
        const Eigen::AlignedBox3f box(Eigen::Vector3f::Zero(), Eigen::Vector3f::Constant(1.6f));
        const auto grid = voxel::gpu_backend()->voxelize(prepared, box, 0.1, 0.1);
        if (!grid.get({ 8, 8, 8 }) || grid.get({ 0, 0, 0 })) {
            throw std::runtime_error("GPU voxel occupancy differs");
        }
        const auto empty = voxel::gpu_backend()->voxelize(prepared, box, 0.1, 1);
        if (empty.voxel_count()) {
            throw std::runtime_error("An empty GPU result must stay empty");
        }
        auto backend = voxel::resolve_backend(voxel::BackendType::Gpu);
        if (!backend->requires_gpu() || backend->voxelize(prepared, box, 0.1, 0.1).masks != grid.masks) {
            throw std::runtime_error("Available GPU did not retain its backend and occupancy");
        }
        {
            // The GPU density cap keeps cutoff=1 empty, while CPU accumulation
            // can produce occupied cells. Backend selection must stay fixed.
            splat::Splat opaque(32, 0);
            for (size_t i = 0; i < opaque.size(); ++i) {
                opaque.set_mean(i, Eigen::Vector3f::Constant(0.5f));
                opaque.set_scale(i, Eigen::Vector3f::Constant(0.125f));
                opaque.set_rotation(i, Eigen::Quaternionf::Identity());
                opaque.set_opacity(i, 1);
            }
            const auto data = voxel::prepare(opaque);
            const Eigen::AlignedBox3f bounds(Eigen::Vector3f::Zero(), Eigen::Vector3f::Ones());
            if (!voxel::cpu_backend()->voxelize(data, bounds, 0.125f, 1).voxel_count() ||
                backend->voxelize(data, bounds, 0.125f, 1).voxel_count() != 0) {
                throw std::runtime_error("Resolved GPU backend retried an empty result on CPU");
            }
        }
        // Verify CommandList::fill with 16-byte-aligned and 4-byte-unaligned non-zero offsets.
        {
            const gpu::ComputeDevice dev;
            constexpr size_t WORDS = 32;
            constexpr size_t BYTES = WORDS * sizeof(uint32_t);
            auto device_buf = dev.create_buffer(BYTES, gpu::BufferMemory::Device);
            auto readback_buf = dev.create_buffer(BYTES, gpu::BufferMemory::Readback);
            auto commands = dev.create_commands();
            auto fence = dev.create_fence();
            commands.begin();
            commands.fill(device_buf, 0xAAAAAAAAu);
            commands.fill(device_buf, 0x11223344u, 7 * sizeof(uint32_t), 1 * sizeof(uint32_t));  // offset=4 (unaligned to 16B)
            commands.fill(device_buf, 0x55667788u, 5 * sizeof(uint32_t), 16 * sizeof(uint32_t)); // offset=64 (16B aligned)
            commands.fill(device_buf, 0x99AABBCCu, 3 * sizeof(uint32_t), 23 * sizeof(uint32_t)); // offset=92 (unaligned to 16B)
            commands.copy(device_buf, readback_buf, BYTES);
            commands.end();
            const auto value = dev.default_queue().submit(commands, fence);
            dev.default_queue().wait_cpu(fence, value);
            std::array<uint32_t, WORDS> actual {};
            readback_buf.read_into(std::as_writable_bytes(std::span(actual)));
            for (size_t i = 0; i < WORDS; ++i) {
                const uint32_t expected_word = (i >= 1 && i < 8)     ? 0x11223344u
                                               : (i >= 16 && i < 21) ? 0x55667788u
                                               : (i >= 23 && i < 26) ? 0x99AABBCCu
                                                                     : 0xAAAAAAAAu;
                if (actual[i] != expected_word) {
                    throw std::runtime_error("CommandList::fill corrupted data at non-zero word offset");
                }
            }
        }
        // Release every resource before recreating the single device context.
        backend.reset();
        {
            gpu::DeviceGuard reset_context;
        }
        gpu::select_device(selected);
        {
            const auto recovered = voxel::resolve_backend(voxel::BackendType::Gpu);
            if (!recovered->requires_gpu() || recovered->voxelize(prepared, box, 0.1, 0.1).masks != grid.masks ||
                recovered->dilate(single, { 1, 2, 1 }).voxel_count() != 45) {
                throw std::runtime_error("Recreated device context changed voxel results");
            }
        }
        {
            // Interleave two disconnected clusters to check stable selection.
            splat::Splat clusters(5, 3);
            const std::array<float, 5> positions { 0.55f, 2.55f, 0.56f, 2.56f, 2.57f };
            for (size_t i = 0; i < clusters.size(); ++i) {
                clusters.set_mean(i, { positions[i], 0.55f, 0.55f });
                clusters.set_scale(i, Eigen::Vector3f::Constant(0.06f));
                clusters.set_rotation(i, Eigen::Quaternionf::Identity());
                clusters.set_opacity(i, 1);
            }
            const Eigen::AlignedBox3f cluster_box(Eigen::Vector3f::Zero(), Eigen::Vector3f(4, 2, 2));
            const voxel::FilterClusterOptions options {
                .voxel_resolution = 0.1f, .opacity_cutoff = 0.1f, .seed = Eigen::Vector3f(2.55f, 0.55f, 0.55f)
            };
            auto selected = voxel::prepare(clusters);
            const auto* allocation = selected.gaussians.data();
            const auto cluster_backend = voxel::gpu_backend();
            voxel::filter_cluster(selected, options, cluster_box, *cluster_backend);
            const std::array<uint32_t, 3> expected_indices { 1, 3, 4 };
            const auto expected = voxel::prepare(clusters.select(expected_indices));
            if (selected.gaussians.data() != allocation || selected.gaussians.size() != expected.gaussians.size() ||
                selected.scene.min() != expected.scene.min() || selected.scene.max() != expected.scene.max()) {
                throw std::runtime_error("Cluster filtering did not compact the selected geometry in place");
            }
            for (size_t i = 0; i < expected.gaussians.size(); ++i) {
                if (selected.gaussians[i].values != expected.gaussians[i].values) {
                    throw std::runtime_error("Cluster filtering changed input order or geometry");
                }
            }
            // An already connected cluster must leave the buffer intact.
            voxel::filter_cluster(selected, options, cluster_box, *cluster_backend);
            if (selected.gaussians.data() != allocation || selected.gaussians.size() != expected.gaussians.size()) {
                throw std::runtime_error("Connected cluster filtering changed the geometry buffer");
            }
            voxel::filter_cluster(
                selected, options, Eigen::AlignedBox3f(Eigen::Vector3f::Constant(10), Eigen::Vector3f::Constant(12)),
                *cluster_backend
            );
            if (!selected.gaussians.empty() || !selected.scene.isEmpty()) {
                throw std::runtime_error("Nonoverlapping cluster bounds must return empty geometry");
            }
        }
        const auto directory =
            std::filesystem::temp_directory_path() /
            ("splat-voxel-links-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        struct Cleanup {
            std::filesystem::path path;
            ~Cleanup() {
                std::error_code error;
                std::filesystem::remove_all(this->path, error);
            }
        } cleanup { directory };
        std::filesystem::create_directories(directory);
        io::write_splat(directory / "source.esz", source);
        const auto path = [&](const char* relative) { return directory / relative; };
        using io::Json;
        pipeline::run(
            { { "version", 1 }, { "gpu", selected },
                { "tasks", Json::array(
                               { { { "type", "Read" },
                                     { "config", { { "inputs", { path("source.esz") } }, { "output", "source" } } } },
                                   { { "type", "AutoChunkLod" },
                                       { "config",
                                           { { "input", "source" }, { "output", "lod" }, { "type", "esz" },
                                               { "levels",
                                                   Json::array({ { { "precision", 1 }, { "scaleBoost", 1 } } }) } } } },
                                   { { "type", "Write" },
                                       { "config", { { "input", "lod" }, { "output", path("scene/lod") } } } },
                                   { { "type", "ExtractLodLevel" },
                                       { "config", { { "input", "lod" }, { "output", "level" }, { "level", 0 } } } },
                                   { { "type", "Voxel" },
                                       { "config", { { "input", "level" }, { "output", path("scene/collision") },
                                                       { "filterCluster", false }, { "voxelResolution", 0.1 } } },
                                       { "release", { "level" } } },
                                   { { "type", "Voxel" },
                                       { "config", { { "input", "source" }, { "output", path("scene/lod/voxel") },
                                                       { "filterCluster", false }, { "voxelResolution", 0.1 } } },
                                       { "release", { "source" } } },
                                   { { "type", "Write" },
                                       { "config", { { "input", "lod" }, { "output", path("mirror/lod") } } },
                                       { "release", { "lod" } } } }
                           ) } }
        );
        const auto first = io::read_json(directory / "scene/lod/lod-meta.json");
        const auto second = io::read_json(directory / "mirror/lod/lod-meta.json");
        const auto same_paths = [](const Json& actual, const Json& expected) {
            return actual.is_array() && expected.is_array() &&
                   std::is_permutation(actual.begin(), actual.end(), expected.begin(), expected.end());
        };
        if (!same_paths(first.at("voxels"), Json::array({ "../collision/voxel-meta.json", "voxel/voxel-meta.json" })) ||
            !same_paths(
                second.at("voxels"),
                Json::array({ "../../scene/collision/voxel-meta.json", "../../scene/lod/voxel/voxel-meta.json" })
            )) {
            throw std::runtime_error("GPU voxel output association or relative paths differ");
        }
        for (const auto& name : first.at("voxels")) {
            const auto metadata = directory / "scene/lod" / name.get<std::filesystem::path>();
            const auto voxel_meta = io::read_json(metadata);
            for (const auto& file : voxel_meta.at("files")) {
                if (!std::filesystem::is_regular_file(metadata.parent_path() / file.get<std::filesystem::path>())) {
                    throw std::runtime_error("LOD voxel link points to missing voxel data");
                }
            }
        }
        run_gpu_lod_contracts(devices, selected, explicit_gpu);
        std::cout << "GPU scalar-oracle, candidate, dilation, and allocation reuse tests passed\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
