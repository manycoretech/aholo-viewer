#include "voxel/voxelize.h"
#include <gpu/context.h>
#include <pipeline/runner.h>
#include <pipeline/tasks/auto_chunk_lod.h>
#include <pipeline/tasks/auto_lod.h>
#include <pipeline/tasks/filter.h>
#include <pipeline/tasks/voxel.h>
#include <splat/splat_lod.h>
#include <voxel/voxel.h>
#include <algorithm>
#include <chrono>
#include <iostream>
#include <sstream>

using namespace splat_transform;
namespace {
void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

class CaptureErrors {
public:
    std::ostringstream output;
    CaptureErrors() : previous_(std::cerr.rdbuf(this->output.rdbuf())) {}
    ~CaptureErrors() { std::cerr.rdbuf(this->previous_); }

private:
    std::streambuf* previous_;
};

class CaptureStream {
public:
    std::ostringstream output;
    explicit CaptureStream(std::ostream& stream) : stream_(stream), previous_(stream.rdbuf(this->output.rdbuf())) {}
    ~CaptureStream() { this->stream_.rdbuf(this->previous_); }

private:
    std::ostream& stream_;
    std::streambuf* previous_;
};

void resolution_contracts(bool gpu_available) {
    gpu::DeviceGuard device_guard;
    pipeline::VoxelTask task;
    pipeline::TaskContext context;
    {
        CaptureErrors errors;
        require(
            task.requires_gpu(io::Json::object(), context),
            "GPU requirement query performed fallback before pipeline device selection"
        );
        require(
            task.requires_gpu({ { "backend", "gpu" } }, context),
            "Explicit GPU request was lost before device selection"
        );
        require(
            !task.requires_gpu({ { "backend", "cpu" } }, context), "Explicit CPU processing requires GPU initialization"
        );
        require(!voxel::resolve_backend(voxel::BackendType::Cpu)->requires_gpu(), "Explicit CPU backend changed");
        require(errors.output.str().empty(), "GPU requirement query or CPU resolution attempted GPU initialization");
    }
    if (!gpu_available) {
        const auto backend = voxel::resolve_backend();
        require(!backend->requires_gpu(), "Unavailable GPU did not resolve to the CPU backend");
        require(
            !voxel::resolve_backend(voxel::BackendType::Gpu)->requires_gpu(),
            "Explicit GPU request did not fall back during resolution"
        );
        splat::Splat source(2, 0);
        for (size_t i = 0; i < source.size(); ++i) {
            source.set_mean(i, Eigen::Vector3f::Constant(0.5f));
            source.set_scale(i, Eigen::Vector3f::Constant(0.125f));
            source.set_rotation(i, Eigen::Quaternionf::Identity());
            source.set_opacity(i, 0.06f);
        }
        const auto prepared = voxel::prepare(source);
        const Eigen::AlignedBox3f bounds(Eigen::Vector3f::Zero(), Eigen::Vector3f::Ones());
        const auto expected = voxel::cpu_backend()->voxelize(prepared, bounds, 0.125f, 0.1f);
        require(expected.voxel_count() > 0, "Fallback fixture must accumulate weak Gaussian contributions");
        {
            CaptureErrors errors;
            const auto result = backend->voxelize(prepared, bounds, 0.125f, 0.1f);
            require(result.masks == expected.masks, "Resolved backend changed CPU geometry or thresholds");
            require(
                backend->dilate(result, { 1, 2, 1 }).masks == voxel::cpu_backend()->dilate(expected, { 1, 2, 1 }).masks,
                "Resolved backend did not keep navigation on CPU"
            );
            require(errors.output.str().empty(), "Resolved CPU backend attempted GPU processing later");
        }
    }
    bool rejected = false;
    try {
        task.requires_gpu({ { "backend", "other" } }, context);
    } catch (const std::runtime_error& error) {
        rejected = std::string_view(error.what()) == "Voxel backend must be cpu or gpu";
    }
    require(rejected, "Invalid backend was silently converted to CPU");
}

void pipeline_contracts(const std::filesystem::path& directory, bool gpu_available) {
    splat::Splat source(32, 0);
    for (size_t i = 0; i < source.size(); ++i) {
        source.set_mean(i, Eigen::Vector3f::Constant(i < 16 ? 0.25f : 2.25f));
        source.set_scale(i, Eigen::Vector3f::Constant(0.2f));
        source.set_rotation(i, Eigen::Quaternionf::Identity());
        source.set_opacity(i, 0.9f);
    }
    const auto path = [&](const std::string& relative) { return directory / relative; };
    if (!gpu_available) {
        io::write_splat(directory / "source.ply", source);
        for (bool filter : { false, true }) {
            const std::string suffix = filter ? "filter" : "main";
            io::Json config { { "input", "source" }, { "backend", "cpu" }, { "voxelResolution", 0.125 },
                { "autoDenseBox", false },
                { "filterCluster", filter ? io::Json { { "seed", { { "x", 2.25 }, { "y", 2.25 }, { "z", 2.25 } } },
                                                { "voxelResolution", 0.25 } }
                                          : io::Json(false) },
                { "nodeEncoding", "compact" }, { "compression", "gzip" }, { "collisionMesh", "faces" },
                { "floorFill", true }, { "floorFillDilation", 0.125 }, { "navExteriorRadius", 0.125 },
                { "navSeed", { { "x", 2 }, { "y", 2 }, { "z", 2 } } },
                { "navCapsule", { { "height", 0.125 }, { "radius", 0.125 } } } };
            for (const std::string backend : { "cpu", "gpu", "default" }) {
                const auto name = backend + '-' + suffix;
                config["output"] = path(name);
                if (backend == "default") {
                    config.erase("backend");
                } else {
                    config["backend"] = backend;
                }
                std::string warnings;
                {
                    CaptureErrors errors;
                    pipeline::run(
                        { { "version", 1 },
                            { "tasks", io::Json::array(
                                           { { { "type", "Read" }, { "config", { { "inputs", { path("source.ply") } },
                                                                                   { "output", "source" } } } },
                                               { { "type", "Voxel" }, { "id", name }, { "config", config } } }
                                       ) } }
                    );
                    warnings = errors.output.str();
                }
                const auto warning = warnings.find("Voxel GPU initialization failed; using CPU for this task");
                require(
                    backend == "cpu" ? warning == std::string::npos : warning != std::string::npos,
                    "Voxel task did not report backend resolution correctly"
                );
                require(
                    warning == std::string::npos ||
                        warnings.find("Voxel GPU initialization failed", warning + 1) == std::string::npos,
                    "Voxel task attempted GPU initialization again after resolving CPU"
                );
                const auto metadata = io::read_json(directory / name / "voxel-meta.json");
                require(metadata.at("nodeCount").get<size_t>() > 0, "Fallback pipeline must write a nonempty octree");
                if (backend == "cpu") {
                    continue;
                }
                const auto expected = io::read_json(directory / ("cpu-" + suffix) / "voxel-meta.json");
                require(metadata == expected, "Fallback pipeline metadata differs from explicit CPU output");
                for (const auto& file : metadata.at("files")) {
                    const auto filename = file.get<std::filesystem::path>();
                    require(
                        io::read_bytes(directory / name / filename) ==
                            io::read_bytes(directory / ("cpu-" + suffix) / filename),
                        "Fallback pipeline binary differs from explicit CPU output"
                    );
                }
                require(
                    io::read_bytes(directory / name / "collision.glb") ==
                        io::read_bytes(directory / ("cpu-" + suffix) / "collision.glb"),
                    "Fallback navigation or mesh output differs from explicit CPU output"
                );
            }
        }
        // Filter tasks that optionally build occupancy on GPU must also fall back cleanly when no GPU is available.
        {
            CaptureErrors errors;
            pipeline::run(
                { { "version", 2 },
                    { "tasks",
                        io::Json::array(
                            { { { "type", "Read" },
                                  { "config", { { "inputs", { path("source.ply") } }, { "output", "source" } } } },
                                { { "type", "Filter" },
                                    { "id", "cluster-fallback" },
                                    { "config",
                                        { { "input", "source" }, { "output", "filtered" }, { "mode", "cluster" },
                                            { "cluster", { { "voxelResolution", 0.25 }, { "opacityCutoff", 0.1 } } } } } } }
                        ) } }
            );
            require(
                errors.output.str().find("Voxel GPU initialization failed; using CPU for this task") != std::string::npos,
                "Filter task did not fall back cleanly when GPU initialization failed"
            );
        }
    }
    bool rejected = false;
    try {
        pipeline::TaskContext context;
        context.set({ { "output", "source" } }, std::make_shared<splat::Splat>(source));
        pipeline::VoxelTask().exec(
            { { "input", "source" }, { "output", path("invalid") }, { "backend", "gpu" },
                { "compression", "invalid" } },
            context
        );
    } catch (const std::runtime_error& error) {
        rejected = std::string_view(error.what()) == "Invalid voxel compression";
    }
    require(rejected, "Invalid configuration was hidden by GPU fallback");
}

splat::Splat make_lod_fallback_cloud(size_t count) {
    splat::Splat cloud(count, 3);
    const Eigen::Quaternionf rot =
        Eigen::Quaternionf(Eigen::AngleAxisf(0.42f, Eigen::Vector3f(2, -1, 2).normalized())).normalized();
    for (size_t page = 0; page < cloud.page_count(); ++page) {
        auto chunk = cloud.pin_write_chunk(page, splat::ColAll, true);
        const auto x = chunk.x(), y = chunk.y(), z = chunk.z(), alpha = chunk.alpha();
        const auto sx = chunk.scale_x(), sy = chunk.scale_y(), sz = chunk.scale_z();
        const auto qx = chunk.quat_x(), qy = chunk.quat_y(), qz = chunk.quat_z(), qw = chunk.quat_w();
        const auto r = chunk.red(), g = chunk.green(), b = chunk.blue();
        for (size_t local = 0; local < chunk.count(); ++local) {
            const size_t i = chunk.start_row() + local;
            x[local] = static_cast<float>(static_cast<int32_t>(i % 25) - 12) * 0.10f;
            y[local] = static_cast<float>(static_cast<int32_t>((i / 25) % 10) - 5) * 0.10f;
            z[local] = static_cast<float>(static_cast<int32_t>(i / 250) - 5) * 0.10f;
            sx[local] = 0.042f;
            sy[local] = 0.036f;
            sz[local] = 0.048f;
            qx[local] = rot.x();
            qy[local] = rot.y();
            qz[local] = rot.z();
            qw[local] = rot.w();
            alpha[local] = 0.72f + 0.05f * static_cast<float>(i % 5);
            r[local] = 0.22f + static_cast<float>(i % 6) * 0.08f;
            g[local] = 0.26f + static_cast<float>((i + 2) % 6) * 0.07f;
            b[local] = 0.31f + static_cast<float>((i + 4) % 6) * 0.06f;
            const auto sh = chunk.sh_row(local);
            for (size_t c = 0; c < sh.size(); ++c) {
                sh[c] = static_cast<float>(static_cast<int32_t>((i * 7 + c * 3) % 19) - 9) * 0.005f;
            }
        }
    }
    return cloud;
}

void lod_resolution_contracts() {
    gpu::DeviceGuard device_guard;
    pipeline::AutoLodTask auto_lod;
    pipeline::AutoChunkLodTask auto_chunk_lod;
    pipeline::TaskContext context;
    {
        CaptureErrors errors;
        require(
            auto_lod.requires_gpu(io::Json::object(), context),
            "AutoLod GPU requirement query failed to default to GPU"
        );
        require(
            auto_lod.requires_gpu({ { "backend", "gpu" } }, context),
            "AutoLod explicit GPU request was lost before device selection"
        );
        require(
            !auto_lod.requires_gpu({ { "backend", "cpu" } }, context),
            "AutoLod explicit CPU request required GPU initialization"
        );
        require(
            auto_chunk_lod.requires_gpu(io::Json::object(), context),
            "AutoChunkLod GPU requirement query failed to default to GPU"
        );
        require(
            auto_chunk_lod.requires_gpu({ { "backend", "gpu" } }, context),
            "AutoChunkLod explicit GPU request was lost before device selection"
        );
        require(
            !auto_chunk_lod.requires_gpu({ { "backend", "cpu" } }, context),
            "AutoChunkLod explicit CPU request required GPU initialization"
        );
        require(!splat::lod::requires_gpu(splat::lod::BackendType::Cpu), "LOD CPU backend requires GPU");
        require(splat::lod::requires_gpu(splat::lod::BackendType::Gpu), "LOD GPU backend lost GPU requirement");
        require(errors.output.str().empty(), "LOD requires_gpu query emitted stderr output or initialized GPU");
    }
    for (const pipeline::BaseTask* lod_task :
        { static_cast<const pipeline::BaseTask*>(&auto_lod), static_cast<const pipeline::BaseTask*>(&auto_chunk_lod) }) {
        for (const io::Json& bad_backend : { io::Json("metal"), io::Json(42) }) {
            bool rejected = false;
            CaptureErrors errors;
            try {
                lod_task->requires_gpu({ { "backend", bad_backend } }, context);
            } catch (const std::runtime_error& error) {
                rejected = std::string_view(error.what()) == "LOD backend must be cpu or gpu";
            }
            require(rejected, "Invalid LOD backend was not rejected by requires_gpu");
            require(errors.output.str().empty(), "Invalid LOD backend query emitted stderr output");
        }
    }
}

void lod_pipeline_contracts(const std::filesystem::path& directory, bool gpu_available) {
    constexpr size_t SOURCE_COUNT = 2500; // > MIN_REDUCE_SIZE (2,000)
    const auto lod_dir = directory / "lod-fallback";
    std::filesystem::create_directories(lod_dir);
    const auto source = make_lod_fallback_cloud(SOURCE_COUNT);
    const auto path = [&](const std::string& relative) { return lod_dir / relative; };

    if (!gpu_available) {
        io::write_splat(path("source.ply"), source, { .enable_morton_sort = false });

        // 1. AutoLod fallback contract: omitted ("default") and explicit "gpu" warn once and match "cpu" bit-for-bit.
        for (const std::string backend : { "cpu", "gpu", "default" }) {
            const auto out_file = path("auto-" + backend + ".ply");
            io::Json config { { "input", "source" }, { "output", "reduced" }, { "ratio", 0.45 } };
            if (backend != "default") {
                config["backend"] = backend;
            }
            std::string warnings;
            {
                CaptureErrors errors;
                pipeline::run(
                    { { "version", 1 },
                        { "tasks",
                            io::Json::array(
                                { { { "type", "Read" },
                                      { "config",
                                          { { "inputs", { path("source.ply") } }, { "output", "source" } } } },
                                    { { "type", "AutoLod" }, { "id", "auto-" + backend }, { "config", config } },
                                    { { "type", "Write" },
                                        { "config",
                                            { { "input", "reduced" }, { "output", out_file },
                                                { "enableMortonSort", false } } } } }
                            ) } }
                );
                warnings = errors.output.str();
            }
            const auto decoded = io::read_splat(out_file);
            require(
                decoded.size() > 0 && decoded.size() <= 1125 && decoded.sh_degree == 3,
                "Fallback AutoLod did not reduce ~2,500-point cloud below target"
            );
            if (backend == "cpu") {
                require(warnings.empty(), "Explicit CPU AutoLod emitted stderr warnings");
            } else {
                require(!warnings.empty(), "Unavailable-GPU AutoLod did not emit fallback warning to stderr");
                require(
                    std::ranges::count(warnings, '\n') == 1,
                    "Unavailable-GPU AutoLod emitted more than one fallback warning"
                );
                require(
                    io::read_bytes(out_file) == io::read_bytes(path("auto-cpu.ply")),
                    "Fallback AutoLod output differs bit-for-bit from explicit CPU output"
                );
            }
        }

        // 2. AutoChunkLod fallback contract: omitted ("default") and explicit "gpu" warn once and match "cpu" bit-for-bit.
        // Keep Level 1 above MIN_REDUCE_SIZE (2,000) so Level 2 also exercises multi-level reduction.
        const io::Json levels = io::Json::array(
            { { { "precision", 1.0 }, { "scaleBoost", 1.0 } },
                { { "precision", 0.85 }, { "scaleBoost", 1.0 } },
                { { "precision", 0.2 }, { "scaleBoost", 1.01 }, { "merged", true }, { "permanent", true } } }
        );
        for (const std::string backend : { "cpu", "gpu", "default" }) {
            const auto out_dir = path("chunk-" + backend);
            io::Json config { { "input", "source" }, { "output", "lod" }, { "type", "esz" }, { "levels", levels } };
            if (backend != "default") {
                config["backend"] = backend;
            }
            std::string warnings;
            {
                CaptureErrors errors;
                pipeline::run(
                    { { "version", 1 },
                        { "tasks",
                            io::Json::array(
                                { { { "type", "Read" },
                                      { "config",
                                          { { "inputs", { path("source.ply") } }, { "output", "source" } } } },
                                    { { "type", "AutoChunkLod" }, { "id", "chunk-" + backend }, { "config", config } },
                                    { { "type", "Write" },
                                        { "config",
                                            { { "input", "lod" }, { "output", out_dir },
                                                { "highPrecision", true }, { "enableMortonSort", true } } } } }
                            ) } }
                );
                warnings = errors.output.str();
            }
            const auto metadata = io::read_json(out_dir / "lod-meta.json");
            size_t level0_total = 0;
            size_t level1_total = 0;
            size_t level2_total = 0;
            for (const auto& node : metadata.at("tree")) {
                level0_total += node.at("lods")[0].at("count").get<size_t>();
                level1_total += node.at("lods")[1].at("count").get<size_t>();
                level2_total += node.at("lods")[2].at("count").get<size_t>();
            }
            require(
                level0_total == SOURCE_COUNT && level1_total > 2000 && level1_total <= 2125 && level2_total > 0 &&
                    level2_total <= 500,
                "Fallback AutoChunkLod did not reduce ~2,500-point cloud across levels"
            );
            if (backend == "cpu") {
                require(warnings.empty(), "Explicit CPU AutoChunkLod emitted stderr warnings");
            } else {
                require(!warnings.empty(), "Unavailable-GPU AutoChunkLod did not emit fallback warning to stderr");
                require(
                    std::ranges::count(warnings, '\n') == 1,
                    "Unavailable-GPU AutoChunkLod emitted more than one fallback warning"
                );
                const auto cpu_dir = path("chunk-cpu");
                require(
                    io::read_bytes(out_dir / "lod-meta.json") == io::read_bytes(cpu_dir / "lod-meta.json"),
                    "Fallback AutoChunkLod metadata differs bit-for-bit from explicit CPU output"
                );
                for (const auto& file : metadata.at("files")) {
                    const auto filename = file.get<std::filesystem::path>();
                    require(
                        io::read_bytes(out_dir / filename) == io::read_bytes(cpu_dir / filename),
                        "Fallback AutoChunkLod chunk binary differs bit-for-bit from explicit CPU output"
                    );
                }
            }
        }
    }

    // 3. Invalid configuration must throw immediately with empty stderr and without consuming the input resource.
    pipeline::TaskContext context;
    context.set({ { "output", "source" } }, std::make_shared<splat::Splat>(source));
    const auto expect_rejected = [&](auto&& fn, std::string_view expected_message, const char* failure_reason) {
        bool rejected = false;
        CaptureErrors errors;
        try {
            fn();
        } catch (const std::runtime_error& error) {
            rejected = std::string_view(error.what()) == expected_message;
        }
        require(rejected, failure_reason);
        require(errors.output.str().empty(), "Invalid LOD configuration triggered GPU fallback stderr output");
        require(
            context.splat_ptr({ { "input", "source" } })->size() == SOURCE_COUNT,
            "Invalid LOD configuration consumed input resource"
        );
    };

    expect_rejected(
        [&] {
            pipeline::AutoLodTask().exec(
                { { "input", "source" }, { "output", "out" }, { "backend", "metal" }, { "ratio", 0.5 } }, context
            );
        },
        "LOD backend must be cpu or gpu",
        "AutoLod did not reject invalid backend"
    );
    expect_rejected(
        [&] {
            pipeline::AutoLodTask().exec(
                { { "input", "source" }, { "output", "out" }, { "backend", "gpu" }, { "splitNormal", "invalid" },
                    { "ratio", 0.5 } },
                context
            );
        },
        "Invalid splitNormal",
        "AutoLod did not reject invalid splitNormal before GPU fallback"
    );
    expect_rejected(
        [&] {
            pipeline::AutoLodTask().exec(
                { { "input", "source" }, { "output", "out" }, { "backend", "gpu" }, { "ratio", 1.5 } }, context
            );
        },
        "Invalid LOD target count",
        "AutoLod did not reject invalid target count before GPU fallback"
    );
    expect_rejected(
        [&] {
            pipeline::AutoChunkLodTask().exec(
                { { "input", "source" }, { "output", "lod" }, { "type", "esz" }, { "backend", "metal" } }, context
            );
        },
        "LOD backend must be cpu or gpu",
        "AutoChunkLod did not reject invalid backend"
    );
    expect_rejected(
        [&] {
            pipeline::AutoChunkLodTask().exec(
                { { "input", "source" }, { "output", "lod" }, { "type", "esz" }, { "backend", "gpu" },
                    { "splitNormal", "invalid" } },
                context
            );
        },
        "Invalid splitNormal",
        "AutoChunkLod did not reject invalid splitNormal before GPU fallback"
    );
    expect_rejected(
        [&] {
            pipeline::AutoChunkLodTask().exec(
                { { "input", "source" }, { "output", "lod" }, { "type", "esz" }, { "backend", "gpu" },
                    { "levels", io::Json::array() } },
                context
            );
        },
        "Invalid LOD configuration",
        "AutoChunkLod did not reject empty levels before GPU fallback"
    );
}

void global_backend_contracts(const std::filesystem::path& directory, bool gpu_available) {
    // 1. Invalid top-level pipeline "backend" and invalid task-level Filter/Voxel "backend" must throw with empty stderr.
    for (const io::Json& bad_backend : { io::Json("metal"), io::Json(123), io::Json(true), io::Json("") }) {
        bool rejected = false;
        CaptureErrors errors;
        try {
            pipeline::run({ { "version", 2 }, { "backend", bad_backend }, { "tasks", io::Json::array() } });
        } catch (const std::runtime_error& error) {
            rejected = std::string_view(error.what()) == "Pipeline backend must be cpu or gpu";
        }
        require(rejected, "Invalid top-level pipeline backend was not rejected");
        require(errors.output.str().empty(), "Invalid top-level pipeline backend emitted stderr output");
    }
    {
        CaptureErrors errors;
        pipeline::run({ { "version", 2 }, { "backend", nullptr }, { "tasks", io::Json::array() } });
        require(errors.output.str().empty(), "Null top-level pipeline backend emitted stderr output");
    }

    constexpr size_t CLUSTER_COUNT = 2500;
    constexpr size_t OUTLIER_COUNT = 20;
    auto source = make_lod_fallback_cloud(CLUSTER_COUNT + OUTLIER_COUNT);
    for (size_t i = CLUSTER_COUNT; i < source.size(); ++i) {
        source.set_mean(i, Eigen::Vector3f::Constant(25.0f));
        source.set_scale(i, Eigen::Vector3f::Constant(0.04f));
        source.set_opacity(i, 0.85f);
    }

    {
        pipeline::TaskContext context;
        context.set({ { "output", "source" } }, std::make_shared<splat::Splat>(source));
        for (const io::Json& bad_backend : { io::Json("metal"), io::Json(123) }) {
            for (const char* mode : { "cluster", "box" }) {
                bool rejected = false;
                CaptureErrors errors;
                try {
                    pipeline::FilterTask().exec(
                        { { "input", "source" }, { "output", "filtered" }, { "mode", mode },
                            { "backend", bad_backend } },
                        context
                    );
                } catch (const std::runtime_error& error) {
                    rejected = std::string_view(error.what()) == "Filter backend must be cpu or gpu";
                }
                require(rejected, "FilterTask did not reject invalid backend");
                require(errors.output.str().empty(), "Invalid Filter backend emitted stderr output");
                require(
                    context.splat_ptr({ { "input", "source" } })->size() == CLUSTER_COUNT + OUTLIER_COUNT,
                    "Invalid Filter backend consumed input resource"
                );
            }
            bool voxel_rejected = false;
            CaptureErrors errors;
            try {
                pipeline::VoxelTask().exec(
                    { { "input", "source" }, { "output", directory / "bad-voxel" }, { "backend", bad_backend } },
                    context
                );
            } catch (const std::runtime_error& error) {
                voxel_rejected = std::string_view(error.what()) == "Voxel backend must be cpu or gpu";
            }
            require(voxel_rejected, "VoxelTask did not reject invalid backend");
            require(errors.output.str().empty(), "Invalid Voxel backend emitted stderr output");
        }
    }

    // 2. Per-task "backend": "gpu" overriding top-level "backend": "cpu" while sibling tasks inherit "cpu".
    const auto mix_dir = directory / "global-override";
    std::filesystem::create_directories(mix_dir);
    const auto source_path = mix_dir / "source.ply";
    io::write_splat(source_path, source, { .enable_morton_sort = false });

    const io::Json levels = io::Json::array(
        { { { "precision", 1.0 }, { "scaleBoost", 1.0 } },
            { { "precision", 0.4 }, { "scaleBoost", 1.01 }, { "merged", true }, { "permanent", true } } }
    );

    const auto run_mixed = [&](const std::string& tag, const std::string& gpu_task_type) {
        io::Json filter_cfg { { "input", "raw" },
            { "output", "filtered" },
            { "mode", "cluster" },
            { "cluster", { { "voxelResolution", 0.5 }, { "opacityCutoff", 0.2 }, { "minContribution", 0.1 } } } };
        io::Json auto_cfg { { "input", "filtered" }, { "output", "single" }, { "ratio", 0.45 } };
        io::Json chunk_cfg { { "input", "filtered" }, { "output", "bundle" }, { "type", "esz" }, { "levels", levels } };
        io::Json voxel_cfg { { "input", "filtered" },
            { "output", mix_dir / (tag + "-voxel") },
            { "voxelResolution", 0.25 },
            { "filterCluster", false } };
        if (gpu_task_type == "Filter") {
            filter_cfg["backend"] = "gpu";
        } else if (gpu_task_type == "AutoLod") {
            auto_cfg["backend"] = "gpu";
        } else if (gpu_task_type == "Voxel") {
            voxel_cfg["backend"] = "gpu";
        }

        std::string stdout_text;
        std::string stderr_text;
        {
            CaptureStream captured_out(std::cout);
            CaptureErrors captured_err;
            pipeline::run(
                { { "version", 2 },
                    { "backend", "cpu" },
                    { "tasks",
                        io::Json::array(
                            { { { "id", "read" },
                                  { "type", "Read" },
                                  { "config", { { "inputs", io::Json::array({ source_path }) }, { "output", "raw" } } } },
                                { { "id", "filter" },
                                    { "type", "Filter" },
                                    { "config", filter_cfg },
                                    { "release", io::Json::array({ "raw" }) } },
                                { { "id", "auto" }, { "type", "AutoLod" }, { "config", auto_cfg } },
                                { { "id", "write-auto" },
                                    { "type", "Write" },
                                    { "config",
                                        { { "input", "single" },
                                            { "output", mix_dir / (tag + "-auto.ply") },
                                            { "enableMortonSort", false } } },
                                    { "release", io::Json::array({ "single" }) } },
                                { { "id", "chunk" }, { "type", "AutoChunkLod" }, { "config", chunk_cfg } },
                                { { "id", "write-chunk" },
                                    { "type", "Write" },
                                    { "config",
                                        { { "input", "bundle" },
                                            { "output", mix_dir / (tag + "-chunk") },
                                            { "enableMortonSort", false } } },
                                    { "release", io::Json::array({ "bundle" }) } },
                                { { "id", "voxel" },
                                    { "type", "Voxel" },
                                    { "config", voxel_cfg },
                                    { "release", io::Json::array({ "filtered" }) } } }
                        ) } }
            );
            stdout_text = captured_out.output.str();
            stderr_text = captured_err.output.str();
        }
        std::cout << stdout_text;
        return std::pair { std::move(stdout_text), std::move(stderr_text) };
    };

    // Case A: AutoLod overrides top-level "cpu" with "gpu"; sibling Filter (cluster), AutoChunkLod, Voxel inherit "cpu".
    {
        const auto [stdout_text, warnings] = run_mixed("autolod-gpu", "AutoLod");
        require(
            stdout_text.find("[Task:GPU]") != std::string::npos &&
                stdout_text.find("initialize GPU adapter") != std::string::npos,
            "Per-task AutoLod backend=gpu override did not log [Task:GPU]"
        );
        require(
            stdout_text.find("Filter generating occupancy") != std::string::npos,
            "Mixed pipeline Filter (cluster) did not generate occupancy"
        );
        if (!gpu_available) {
            require(
                !warnings.empty() && std::ranges::count(warnings, '\n') == 1,
                "Expected exactly one fallback warning from AutoLod backend=gpu override while siblings inherit cpu"
            );
            require(
                warnings.find("Voxel GPU initialization failed") == std::string::npos,
                "Sibling Filter or Voxel attempted GPU initialization despite top-level backend=cpu"
            );
        } else {
            require(warnings.empty(), "Available-GPU AutoLod override unexpectedly emitted stderr warnings");
            require(
                stdout_text.find("[Task:Filter#filter] Voxelizing (CPU) done") != std::string::npos &&
                    stdout_text.find("[Task:Voxel#voxel] Voxelizing (CPU) done") != std::string::npos,
                "Sibling Filter or Voxel did not inherit top-level backend=cpu when AutoLod overrode backend=gpu"
            );
        }
    }

    // Case B: Voxel overrides top-level "cpu" with "gpu"; sibling Filter (cluster), AutoLod, AutoChunkLod inherit "cpu".
    {
        const auto [stdout_text, warnings] = run_mixed("voxel-gpu", "Voxel");
        require(
            stdout_text.find("[Task:GPU]") != std::string::npos &&
                stdout_text.find("initialize GPU adapter") != std::string::npos,
            "Per-task Voxel backend=gpu override did not log [Task:GPU]"
        );
        if (!gpu_available) {
            require(
                warnings.find("Voxel GPU initialization failed; using CPU for this task") != std::string::npos &&
                    std::ranges::count(warnings, '\n') == 1,
                "Expected single Voxel fallback warning while sibling Filter/AutoLod/AutoChunkLod inherit cpu"
            );
        } else {
            require(warnings.empty(), "Available-GPU Voxel override unexpectedly emitted stderr warnings");
            require(
                stdout_text.find("[Task:Filter#filter] Voxelizing (CPU) done") != std::string::npos &&
                    stdout_text.find("[Task:Voxel#voxel] Voxelizing (GPU) done") != std::string::npos,
                "Sibling Filter (cluster) did not inherit top-level backend=cpu when Voxel overrode backend=gpu"
            );
        }
    }

    // Case C: Filter (cluster) overrides top-level "cpu" with "gpu"; sibling AutoLod, AutoChunkLod, Voxel inherit "cpu".
    if (!gpu_available) {
        const auto [stdout_text, warnings] = run_mixed("filter-gpu", "Filter");
        require(
            stdout_text.find("[Task:GPU]") == std::string::npos,
            "Filter backend=gpu override changed FilterTask::requires_gpu contract"
        );
        require(
            warnings.find("Voxel GPU initialization failed; using CPU for this task") != std::string::npos &&
                std::ranges::count(warnings, '\n') == 1,
            "Expected single Filter fallback warning while sibling AutoLod/AutoChunkLod/Voxel inherit cpu"
        );
    }
}
} // namespace

int main() {
    const bool gpu_available = !gpu::enumerate_devices().empty();
    const auto directory =
        std::filesystem::temp_directory_path() /
        ("splat-voxel-fallback-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(directory);
    try {
        resolution_contracts(gpu_available);
        pipeline_contracts(directory, gpu_available);
        lod_resolution_contracts();
        lod_pipeline_contracts(directory, gpu_available);
        global_backend_contracts(directory, gpu_available);
        const auto cleanup = std::filesystem::weakly_canonical(directory);
        require(
            cleanup.parent_path() == std::filesystem::weakly_canonical(std::filesystem::temp_directory_path()),
            "Unexpected test cleanup directory"
        );
        std::filesystem::remove_all(cleanup);
        if (gpu_available) {
            std::cout << "Voxel backend configuration contracts passed (unavailable-GPU fallback skipped: compatible GPU present)\n";
        } else {
            std::cout << "Voxel backend resolution and unavailable-GPU pipeline contracts passed\n";
        }
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << "\nArtifacts: " << directory << '\n';
        return 1;
    }
}
