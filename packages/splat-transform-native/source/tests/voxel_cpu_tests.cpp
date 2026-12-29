#include "voxel/voxelize.h"
#include <pipeline/runner.h>
#include <pipeline/tasks/voxel.h>
#include <utility/thread_pool.h>
#include <voxel/voxel.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <limits>
#include <sstream>

using namespace splat_transform;
namespace {
void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

// Independent voxel-first reference: double precision matrix rotation and a
// serial scan of every Gaussian, without spatial bins, jobs, or early exit.
voxel::Grid reference(
    const voxel::PreparedData& data, const Eigen::AlignedBox3f& bounds, float resolution, float cutoff
) {
    voxel::Grid output(
        { static_cast<int32_t>(std::lround(bounds.sizes().x() / resolution)),
            static_cast<int32_t>(std::lround(bounds.sizes().y() / resolution)),
            static_cast<int32_t>(std::lround(bounds.sizes().z() / resolution)) }
    );
    const double threshold = -std::log1p(-std::min(static_cast<double>(cutoff), 1.0 - 1e-8));
    for (int32_t z = 0; z < output.size[2]; ++z) {
        for (int32_t y = 0; y < output.size[1]; ++y) {
            for (int32_t x = 0; x < output.size[0]; ++x) {
                const Eigen::Vector3i cell { x, y, z };
                const Eigen::Vector3d center =
                    bounds.min().cast<double>() + (Eigen::Vector3d(x, y, z).array() + 0.5).matrix() * resolution;
                float density = 0;
                bool touched = false;
                for (const auto& gaussian : data.gaussians) {
                    const auto& g = gaussian.values;
                    if (!(g[3] > voxel::ALPHA_THRESHOLD)) {
                        continue;
                    }
                    bool inside = true;
                    for (int32_t a = 0; a < 3; ++a) {
                        inside &= cell[a] >= std::floor((g[a] - g[11 + a] - bounds.min()[a]) / resolution) &&
                                  cell[a] <= std::ceil((g[a] + g[11 + a] - bounds.min()[a]) / resolution);
                    }
                    if (!inside) {
                        continue;
                    }
                    const Eigen::Vector3d mean(g[0], g[1], g[2]);
                    const Eigen::Vector3d difference = mean.cwiseMax((center.array() - resolution * 0.5).matrix())
                                                           .cwiseMin((center.array() + resolution * 0.5).matrix()) -
                                                       mean;
                    const Eigen::Quaterniond rotation(g[4], g[5], g[6], g[7]);
                    const Eigen::Vector3d local = (rotation.toRotationMatrix().transpose() * difference)
                                                      .cwiseQuotient(Eigen::Vector3d(g[8], g[9], g[10]).cwiseMax(1e-8));
                    const double distance = local.squaredNorm();
                    if (distance <= -2 * std::log(static_cast<double>(voxel::ALPHA_THRESHOLD) / g[3])) {
                        density += static_cast<float>(g[3] * std::exp(-0.5 * distance));
                        touched = true;
                    }
                }
                if (touched && density >= threshold) {
                    output.set(cell);
                }
            }
        }
    }
    return output;
}

void numerical_contracts() {
    const Eigen::AlignedBox3f bounds(Eigen::Vector3f(-2, -1.5f, -1), Eigen::Vector3f(2, 1.5f, 1.5f));
    splat::Splat source(37, 0);
    for (size_t i = 0; i < source.size(); ++i) {
        source.set_mean(
            i, { static_cast<float>(static_cast<int32_t>(i % 9) - 4) * 0.5625f,
                   static_cast<float>(static_cast<int32_t>(i % 7) - 3) * 0.4375f,
                   static_cast<float>(static_cast<int32_t>(i % 5) - 2) * 0.3125f }
        );
        source.set_scale(i, { 0.125f, 0.25f, 0.1875f });
        source.set_opacity(i, 0.05f + static_cast<float>(i % 4) * 0.15f);
        source.set_rotation(
            i, Eigen::Quaternionf(
                   Eigen::AngleAxisf(static_cast<float>(i) * 0.2f, Eigen::Vector3f(1, 2, 3).normalized())
               )
        );
    }
    const auto prepared = voxel::prepare(source);
    for (float cutoff : { 0.0f, 0.1f, 0.7f, 1.0f }) {
        const auto actual = voxel::cpu_backend()->voxelize(prepared, bounds, 0.125f, cutoff);
        const auto expected = reference(prepared, bounds, 0.125f, cutoff);
        require(actual.masks == expected.masks, "CPU batches differ from serial voxel-first density reference");
    }

    splat::Splat weak(2, 0);
    for (size_t i = 0; i < weak.size(); ++i) {
        weak.set_mean(i, Eigen::Vector3f::Constant(0.5f));
        weak.set_scale(i, Eigen::Vector3f::Constant(0.125f));
        weak.set_rotation(i, Eigen::Quaternionf::Identity());
        weak.set_opacity(i, 0.06f);
    }
    const Eigen::AlignedBox3f unit(Eigen::Vector3f::Zero(), Eigen::Vector3f::Constant(1));
    require(
        voxel::cpu_backend()->voxelize(voxel::prepare(weak), unit, 0.125f, 0.1f).get({ 3, 3, 3 }),
        "Small CPU input lost the accumulated contribution of weak Gaussians"
    );
    splat::Splat opaque(32, 0);
    const auto base_point = weak.get(0);
    for (size_t i = 0; i < opaque.size(); ++i) {
        auto g = base_point;
        g.opacity = 1;
        opaque.set(i, g);
    }
    require(
        voxel::cpu_backend()->voxelize(voxel::prepare(opaque), unit, 0.125f, 1).get({ 3, 3, 3 }),
        "CPU cutoff=1 inherited the GPU density cap"
    );
    for (size_t i = 0; i < opaque.size(); ++i) {
        opaque.set_opacity(i, voxel::ALPHA_THRESHOLD);
    }
    require(
        voxel::cpu_backend()->voxelize(voxel::prepare(opaque), unit, 0.125f, 0).voxel_count() == 0,
        "CPU alpha threshold must exclude negligible Gaussians"
    );
    opaque.set_opacity(0, 1);
    opaque.set_attribute(0, splat::ScaleX, std::numeric_limits<float>::quiet_NaN());
    require(
        voxel::cpu_backend()->voxelize(voxel::prepare(opaque), unit, 0.125f, 0).voxel_count() == 0,
        "CPU candidate generation accepted nonfinite geometry"
    );
    require(
        voxel::cpu_backend()->voxelize(voxel::prepare({}), unit, 0.125f, 0.1f).voxel_count() == 0,
        "Empty CPU input generated occupied voxels"
    );

    // The origin is in cell 10 at 0.1f resolution, closer to cell 11 than to cell 8.
    const Eigen::AlignedBox3f island_bounds(Eigen::Vector3f(-1.0f, 0, 0), Eigen::Vector3f(0.6f, 0.4f, 0.4f));
    voxel::Occupancy islands { voxel::Grid({ 16, 4, 4 }), island_bounds, { 0.1f, 0.1f } };
    islands.grid().set({ 8, 0, 0 });
    islands.grid().set({ 11, 0, 0 });
    splat::Splat points(2, 0);
    points.set_mean(0, { -0.15f, 0.05f, 0.05f });
    points.set_mean(1, { 0.15f, 0.05f, 0.05f });
    require(
        voxel::filter_indices(points, islands, 0.1f, true) == std::vector<uint32_t> { 1 },
        "Cluster seed must use the same float cell coordinates as Gaussian centers"
    );
}

void scheduling_contracts() {
    splat::Splat source(8201, 0);
    {
        auto chunk = source.pin_write_chunk(0, splat::ColGeometry, true);
        const auto x = chunk.x(), y = chunk.y(), z = chunk.z(), alpha = chunk.alpha();
        const auto sx = chunk.scale_x(), sy = chunk.scale_y(), sz = chunk.scale_z();
        const auto qx = chunk.quat_x(), qy = chunk.quat_y(), qz = chunk.quat_z(), qw = chunk.quat_w();
        for (size_t i = 0; i < chunk.count(); ++i) {
            x[i] = static_cast<float>(i % 31) * 0.125f;
            y[i] = static_cast<float>(i % 13) * 0.125f;
            z[i] = static_cast<float>(i % 17) * 0.125f;
            sx[i] = 0.0625f;
            sy[i] = 0.0625f;
            sz[i] = 0.0625f;
            qx[i] = 0.0f;
            qy[i] = 0.0f;
            qz[i] = 0.0f;
            qw[i] = 1.0f;
            alpha[i] = 0.08f;
        }
    }
    const auto prepared = voxel::prepare(source);
    const Eigen::AlignedBox3f bounds(Eigen::Vector3f::Constant(-0.5f), Eigen::Vector3f(4.5f, 2.5f, 2.5f));
    const auto expected = voxel::cpu_backend()->voxelize(prepared, bounds, 0.125f, 0.2f);
    require(expected.voxel_count() > 0, "Parallel CPU fixture must contain occupied voxels");
    auto& pool = utility::threading::default_pool();
    // Fill the same pool with parent jobs; each parent submits its own candidate
    // and evaluation work. This catches nested-wait starvation and map races.
    utility::threading::TaskGroup<void> jobs(pool, pool.thread_count());
    for (size_t i = 0; i < pool.thread_count(); ++i) {
        jobs.submit([&] {
            const auto actual = voxel::cpu_backend()->voxelize(prepared, bounds, 0.125f, 0.2f);
            require(actual.masks == expected.masks, "CPU scheduling changed deterministic occupancy");
        });
    }
    for (size_t i = 0; i < jobs.size(); ++i) {
        jobs.get(i);
    }
}

void pipeline_contracts(const std::filesystem::path& directory) {
    splat::Splat source(32, 3);
    for (size_t i = 0; i < source.size(); ++i) {
        source.set_mean(i, Eigen::Vector3f::Constant(i < 16 ? 0.25f : 2.25f));
        source.set_scale(i, Eigen::Vector3f::Constant(0.2f));
        source.set_opacity(i, 0.9f);
        source.set_rotation(i, Eigen::Quaternionf::Identity());
    }
    const Eigen::AlignedBox3f box(Eigen::Vector3f::Constant(-1), Eigen::Vector3f::Constant(4));
    auto prepared = voxel::prepare(source);
    const io::Json selection { { "seed", { { "x", 2.25 }, { "y", 2.25 }, { "z", 2.25 } } }, { "voxelResolution", 0.25 },
        { "opacityCutoff", 0.8 }, { "minContribution", 0.2 } };
    const voxel::FilterClusterOptions cluster { .voxel_resolution = 0.25f,
        .opacity_cutoff = 0.8f,
        .min_contribution = 0.2f,
        .seed = Eigen::Vector3f::Constant(2.25f) };
    voxel::filter_cluster(prepared, cluster, box, *voxel::cpu_backend());
    require(
        prepared.gaussians.size() == 16 && prepared.gaussians.front().values[0] == 2.25f,
        "CPU cluster filtering did not use the requested component"
    );
    pipeline::TaskContext context;
    pipeline::VoxelTask task;
    require(task.requires_gpu(io::Json::object(), context), "Voxel default backend must remain GPU");
    require(task.requires_gpu({ { "backend", "gpu" } }, context), "Explicit GPU backend lost device initialization");
    require(!task.requires_gpu({ { "backend", "cpu" } }, context), "CPU backend requires a GPU");
    auto path = [&](const std::string& file) { return directory / file; };
    io::write_splat(directory / "source.ply", source, { .enable_morton_sort = false });
    const auto decoded = io::read_splat(directory / "source.ply");
    const auto equal_output = [&](const std::string& name, const voxel::Options& options) {
        const auto direct = directory / (name + "-direct");
        voxel::write(decoded, direct, options);
        const auto expected = io::read_json(direct / "voxel-meta.json");
        require(
            io::read_json(directory / name / "voxel-meta.json") == expected, "Pipeline options changed voxel metadata"
        );
        for (const auto& file : expected.at("files")) {
            const auto filename = file.get<std::filesystem::path>();
            require(
                io::read_bytes(directory / name / filename) == io::read_bytes(direct / filename),
                "Pipeline options changed voxel occupancy or encoding"
            );
        }
        require(
            std::filesystem::exists(directory / name / "collision.glb") ==
                std::filesystem::exists(direct / "collision.glb"),
            "Pipeline changed collision mesh enablement"
        );
        if (std::filesystem::exists(direct / "collision.glb")) {
            require(
                io::read_bytes(directory / name / "collision.glb") == io::read_bytes(direct / "collision.glb"),
                "Pipeline options changed navigation or collision mesh"
            );
        }
    };
    context.set({ { "output", "source" } }, std::make_shared<splat::Splat>(decoded));
    task.exec({ { "input", "source" }, { "output", path("defaults") }, { "backend", "cpu" } }, context);
    equal_output("defaults", { .backend = voxel::BackendType::Cpu });
    for (const std::string encoding : { "raw", "compact" }) {
        for (const std::string compression : { "none", "gzip", "zstd" }) {
            const auto name = encoding + '-' + compression;
            voxel::Options options;
            options.backend = voxel::BackendType::Cpu;
            options.voxel_resolution = 0.125f;
            options.box = box;
            options.auto_dense_box.reset();
            options.filter_cluster = cluster;
            options.node_encoding = encoding == "raw" ? voxel::NodeEncoding::Raw : voxel::NodeEncoding::Compact;
            options.compression = compression == "none"   ? voxel::Compression::None
                                  : compression == "gzip" ? voxel::Compression::Gzip
                                                          : voxel::Compression::Zstd;
            options.collision_mesh = encoding == "raw" ? voxel::CollisionMesh::Faces : voxel::CollisionMesh::Smooth;
            options.navigation = { .floor_fill = true,
                .floor_dilation = 0.125f,
                .exterior_radius = 0.125f,
                .capsule_height = 0.125f,
                .capsule_radius = 0.125f,
                .seed = Eigen::Vector3f::Constant(2) };
            io::Json config { { "input", "source" }, { "output", path(name) }, { "backend", "cpu" },
                { "voxelResolution", 0.125 }, { "filterCluster", selection }, { "autoDenseBox", false },
                { "box", { { "minCorner", { -1, -1, -1 } }, { "maxCorner", { 4, 4, 4 } } } },
                { "nodeEncoding", encoding }, { "compression", compression },
                { "collisionMesh", encoding == "raw" ? "faces" : "smooth" }, { "floorFill", true },
                { "floorFillDilation", 0.125 }, { "navExteriorRadius", 0.125 },
                { "navSeed", { { "x", 2 }, { "y", 2 }, { "z", 2 } } },
                { "navCapsule", { { "height", 0.125 }, { "radius", 0.125 } } } };
            if (compression == "gzip") {
                config["autoDenseBox"] = true;
                options.auto_dense_box.emplace();
            } else if (compression == "zstd") {
                config["autoDenseBox"] = { { "minimumAxisInflation", 0.5 }, { "minimumVolumeInflation", 0.5 },
                    { "targetCenterKeepRatio", 0.9 }, { "minimumCenterKeepRatio", 0.8 } };
                options.auto_dense_box = voxel::DenseBoxOptions { 0.5f, 0.5f, 0.9f, 0.8f };
                config["collisionMesh"] = true;
                options.collision_mesh = voxel::CollisionMesh::Smooth;
            }
            pipeline::run(
                { { "version", 1 }, { "gpu", std::numeric_limits<uint32_t>::max() },
                    { "tasks", io::Json::array(
                                   { { { "type", "Read" }, { "config", { { "inputs", { path("source.ply") } },
                                                                           { "output", "source" } } } },
                                       { { "type", "Voxel" }, { "id", "cpu" }, { "config", config } },
                                       { { "type", "Write" },
                                           { "config", { { "input", "source" }, { "output", path("after.ply") },
                                                           { "enableMortonSort", false } } } } }
                               ) } }
            );
            require(
                io::read_bytes(directory / "after.ply") == io::read_bytes(directory / "source.ply"),
                "CPU voxel processing mutated its source resource"
            );
            const auto metadata = io::read_json(directory / name / "voxel-meta.json");
            require(
                metadata.at("nodeEncoding") == encoding && metadata.at("compression") == compression,
                "CPU voxel output options were lost"
            );
            require(
                metadata.at("nodeCount").get<size_t>() > 0 &&
                    std::filesystem::exists(directory / name / metadata.at("files")[0].get<std::string>()),
                "CPU pipeline did not write a nonempty octree"
            );
            equal_output(name, options);
        }
    }
    bool rejected = false;
    try {
        task.requires_gpu({ { "backend", "other" } }, context);
    } catch (const std::runtime_error& error) {
        rejected = std::string(error.what()).find("backend must be cpu or gpu") != std::string::npos;
    }
    require(rejected, "Invalid voxel backend was not rejected");
}
} // namespace

int main() {
    const auto directory =
        std::filesystem::temp_directory_path() /
        ("splat-voxel-cpu-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(directory);
    try {
        numerical_contracts();
        scheduling_contracts();
        pipeline_contracts(directory);
        std::filesystem::remove_all(directory);
        std::cout << "CPU voxel numerical, nested scheduling, and pipeline contracts passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << "\nArtifacts: " << directory << '\n';
        return 1;
    }
}
