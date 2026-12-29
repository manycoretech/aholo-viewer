#include "voxel/voxelize.h"
#include <gpu/context.h>
#include <pipeline/runner.h>
#include <pipeline/tasks/voxel.h>
#include <voxel/voxel.h>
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
