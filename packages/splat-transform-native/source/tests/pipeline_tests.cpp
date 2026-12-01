#include "spatial/cluster_schedule.h"
#include "spatial/emeans_gpu.h"
#include "voxel/grid.h"
#include <gpu/compute.h>
#include <io/file.h>
#include <io/spz.h>
#include <pipeline/runner.h>
#include <pipeline/tasks/write.h>
#include <voxel/voxel.h>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <numeric>
#include <random>

using namespace splat_transform;
namespace {
void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}
void emeans_workspace_budget() {
    // A 13.6M-point SH3 input exceeds both the old 2 GiB gate and a single 32 MiB label binding.
    constexpr size_t rows = 13632559, capacity = 65536, chunk = 65536;
    spatial::ClusterLimits limits { 32 * 1024 * 1024, 65535, size_t { 4 } * 1024 * 1024 * 1024 };
    const auto plan = [&](size_t max_chunk_rows) {
        return spatial::EmeansWorkspace::plan(rows, 45, capacity, max_chunk_rows, limits);
    };
    const auto work = plan(chunk);
    const size_t minimum = plan(1).device_bytes;
    require(work.chunk_rows == chunk && work.device_bytes == 2766357692ULL, "Incorrect SH3 resident workspace");
    limits.memory_bytes = work.device_bytes;
    require(plan(chunk).device_bytes == limits.memory_bytes, "An exact e-means budget must fit");
    --limits.memory_bytes;
    require(plan(chunk).chunk_rows == chunk - 1, "e-means member scratch should shrink to the budget");
    limits.memory_bytes = minimum;
    require(plan(chunk).chunk_rows == 1, "The minimum resident e-means workspace must fit");
    --limits.memory_bytes;
    try {
        plan(chunk);
        throw std::runtime_error("Accepted an e-means workspace over budget");
    } catch (const gpu::AllocationFailure&) {
    }
    limits.memory_bytes = work.device_bytes;
    limits.workgroups = 1;
    require(plan(chunk).chunk_rows == 128, "e-means chunk exceeds the dispatch limit");
    limits.storage_buffer_bytes = work.sum_bytes - 1;
    try {
        plan(chunk);
        throw std::runtime_error("Accepted a centroid table over the binding limit");
    } catch (const gpu::AllocationFailure&) {
    }
}
void emeans_dispatch_size() {
    using namespace std::chrono_literals;
    auto check_limit = [&](uint32_t entries, size_t stride, size_t chunk_rows, uint32_t expected_first, uint32_t expected) {
        spatial::EmeansDispatchSize dispatch;
        dispatch.reset(entries, stride, chunk_rows);
        const auto first = dispatch.rows();
        require(first == expected_first, "Initial e-means dispatch must respect the cold work and storage chunk limits");
        dispatch.observe(37, 1ms, 0ms);
        require(dispatch.rows() == first, "A short tail cannot establish throughput for a larger dispatch");
        for (size_t i = 0; i < 24; ++i) {
            dispatch.observe(dispatch.rows(), 1ms, 0ms);
        }
        require(dispatch.rows() == expected, "Fast timings exceeded the e-means submission work limit");
        dispatch.observe(expected, 70ms, 70ms);
        require(dispatch.rows() == expected, "An on-target submission changed the dispatch size");
        dispatch.observe(expected, 280ms, 260ms);
        require(dispatch.rows() == expected, "One slow sample should not change the regular dispatch size");
        dispatch.observe(expected, 320ms, 280ms);
        const auto expected_halved = std::max<uint32_t>(128, expected / 2 / 128 * 128);
        require(dispatch.rows() <= expected_halved && dispatch.rows() >= 128, "Sustained GPU pressure did not shorten the next dispatch");
        dispatch.observe(1, 1100ms, 1000ms);
        require(dispatch.rows() == 128, "A slow tail must return to the minimum dispatch");
        dispatch.observe(expected, 1100ms, 1000ms);
        require(dispatch.rows() == 128, "Delayed feedback from an older packet increased a reduced dispatch size");
    };
    check_limit(4096, 48, 65536, 65536, 262144);
    check_limit(4096, 48, 131072, 65536, 262144);
    check_limit(4096, 72, 65536, 58240, 262144);
    check_limit(32768, 48, 65536, 10880, 262144);
    check_limit(65536, 48, 65536, 5376, 262144);
    check_limit(262144, 72, 65536, 896, 262144);
    check_limit(262144, 76, 65536, 768, 262144);
    check_limit(4096, 12, 512, 512, 2048);
    check_limit(4096, 48, 3000, 2944, 11904);
    spatial::EmeansDispatchSize probe;
    probe.reset(4096, 48, 65536);
    probe.observe(65536, 400ms, 0ms);
    require(probe.rows() == 65536, "A delayed host poll must not calibrate GPU throughput");
    probe.observe(65536, 12ms, 12ms);
    require(probe.rows() == 262144, "One completed GPU sample must estimate the next packet size");
    probe.reset(8192, 48, 65536);
    require(probe.rows() == 131072, "Doubling the palette must scale the measured row count");
    probe.observe(131000, 20ms, 16ms);
    require(probe.rows() == 131072, "One fast sample must not grow the workload");
    probe.observe(131000, 20ms, 16ms);
    require(probe.rows() == 261888, "Two fast unaligned full packets must grow the workload");
    probe.observe(261888, 300ms, 280ms);
    probe.observe(261888, 90ms, 80ms);
    probe.observe(261888, 300ms, 280ms);
    require(probe.rows() == 261888, "An isolated wakeup stall caused a downshift");
    probe.observe(261888, 320ms, 280ms);
    require(probe.rows() == 65408, "Consecutive slow waits must scale work toward the target duration");
    probe.observe(131072, 450ms, 400ms, true);
    require(probe.rows() == 65408, "A wait covering two packets was attributed to a single dispatch");
    probe.observe(65408, 1100ms, 1000ms, true);
    require(probe.rows() == 16256, "A one-second blocking wait must reduce work immediately");
    probe.observe(65408, 1500ms, 0ms);
    require(probe.rows() == 16256, "A late host poll for completed work must not trigger emergency backoff");
    spatial::EmeansDispatchSize flagship;
    flagship.reset(65536, 48, 65536);
    flagship.observe(5376, 3ms, 3ms);
    require(flagship.rows() == 86016, "Cold start at 65536 entries must calibrate conservatively");
    flagship.observe(65536, 8ms, 8ms);
    flagship.observe(65536, 8ms, 8ms);
    require(flagship.rows() == 131072, "Fast whole-chunk completions must cross chunk boundaries without stalling");
    flagship.observe(131072, 16ms, 16ms);
    flagship.observe(131072, 16ms, 16ms);
    require(flagship.rows() == 262144, "Fast GPUs must reach four chunks at 65536 entries");
    flagship.reset(262144, 76, 65536);
    require(flagship.rows() == 46720, "Fast GPUs must not be clamped to a static SH-term limit on SOG v3 SH4");
    spatial::EmeansDispatchSize moderate;
    moderate.reset(4096, 48, 65536);
    moderate.observe(65536, 96ms, 96ms);
    require(moderate.rows() == 32768, "Slow GPUs must calibrate below one chunk from measured duration");
    moderate.observe(32768, 42ms, 42ms);
    moderate.observe(32768, 42ms, 42ms);
    require(moderate.rows() == 32768, "Near-target packets must not double into preemption territory");
    moderate.observe(32768, 30ms, 30ms);
    moderate.observe(32768, 30ms, 30ms);
    require(moderate.rows() == 52352, "Moderately fast packets must scale proportionally toward the target duration");
}
void lloyd_submission_size() {
    const size_t batch = 615296, sample = 131072;
    require(spatial::lloyd_submission_rows(batch, sample, 0.074) == batch, "Fast Lloyd batch lost its cached recording");
    require(spatial::lloyd_submission_rows(2 * sample, sample, 0.25) == sample, "Long Lloyd batch did not target 250 ms");
    require(spatial::lloyd_submission_rows(sample, 2 * sample, 0.6) == sample, "Stale feedback shrank a safe Lloyd batch");
    require(spatial::lloyd_submission_rows(428544, 318208, 1.06, 428544 / 4) == 107136, "Runtime backoff ignored its per-step floor");
    require(spatial::lloyd_submission_rows(1024, 1, 1.0) == 128, "Lloyd dispatch must retain one workgroup");
    require(spatial::lloyd_submission_rows(37, 1, 1.0) == 37, "Lloyd dispatch grew past the input size");
}
void save_json(const std::filesystem::path& path, const io::Json& json) {
    const auto text = json.dump();
    io::write_bytes(path, std::as_bytes(std::span(text)));
}
void write_options(const std::filesystem::path& directory, const splat::Splat& source) {
    pipeline::TaskContext context;
    context.set({ { "output", "source" } }, std::make_shared<splat::Splat>(source));
    std::vector<uint32_t> indices(source.size());
    std::iota(indices.begin(), indices.end(), 0);
    for (int32_t version : { 3, 4 }) {
        for (int32_t level : { 0, 1, 9 }) {
            const auto path = directory / "options.spz";
            io::Json config { { "input", "source" }, { "output", path }, { "version", version },
                { "enableMortonSort", false } };
            if (level) {
                config["compressLevel"] = level;
            }
            pipeline::WriteTask().exec(config, context);
            const auto expected = io::SpzFile(version, level ? level : 6).write(source, indices);
            require(io::read_bytes(path) == expected, "Pipeline lost SPZ version, compression level, or row order");
        }
    }
}
void sh_quantization_options(const std::filesystem::path& directory) {
    auto source = std::make_shared<splat::Splat>(1, 4);
    auto& point = source->gaussians.front();
    point.scale.setOnes();
    constexpr std::array<float, 3> rgb { 13.0f / 128, -13.0f / 128, 1.0f };
    for (size_t c = 0; c < source->sh_count(); ++c) {
        point.attribute(splat::ShOffset + c) = rgb[c % 3];
    }
    pipeline::TaskContext context;
    context.set({ { "output", "source" } }, source);
    pipeline::WriteTask task;
    for (const auto& [name, version] :
        { std::pair { "bits-v3.spz", 3 }, { "bits-v4.spz", 4 }, { "bits.uspz", 3 }, { "bits.esz", 2 } }) {
        const auto path = directory / name;
        io::Json config { { "input", "source" }, { "output", path }, { "version", version },
            { "shBits", { 9, 0, 6 } } };
        task.exec(config, context);
        const auto decoded = io::read_splat(path);
        require(decoded.size() == 1 && decoded.sh_degree == (version == 4 ? 4u : 3u), "Unexpected output SH degree");
        for (size_t c = 0; c < decoded.sh_count(); ++c) {
            // [9, 0, 6] clamps to [8, 1, 6]. The positive endpoint saturates at byte 255.
            const int magnitude = c < 9 ? 13 : c < 24 ? 0
                                           : c < 45   ? 12
                                                      : 16;
            const std::array<int, 3> expected { magnitude, -magnitude, 127 };
            require(
                decoded.gaussians.front().attribute(splat::ShOffset + c) == expected[c % 3] / 128.0f,
                "Wrong quantization for SH band or channel"
            );
        }
        if (version == 4) {
            config["shBits"] = { 9, 0, 6, 8 };
            task.exec(config, context);
            const auto explicit_fourth = io::read_splat(path);
            require(explicit_fourth.gaussians[0].sh[48] == rgb[0], "SPZ v4 ignored the fourth SH bit count");
        }
        config.erase("shBits");
        task.exec(config, context);
        const auto default_bytes = io::read_bytes(path);
        config["shBits"] = { 5, 4, 4 };
        task.exec(config, context);
        require(io::read_bytes(path) == default_bytes, "Explicit default shBits changed output bytes");
    }
    const auto path = directory / "bits-high.esz";
    io::Json config { { "input", "source" }, { "output", path }, { "highPrecision", true } };
    task.exec(config, context);
    const auto high_bytes = io::read_bytes(path);
    config["shBits"] = { 1, 8, 2 };
    task.exec(config, context);
    require(io::read_bytes(path) == high_bytes, "High-precision ESZ must keep its fixed RGB widths");
}
void write_gpu_requirements() {
    pipeline::TaskContext context;
    auto source = std::make_shared<splat::Splat>(1, 0);
    context.set({ { "output", "source" } }, source);
    pipeline::WriteTask task;
    // Encoding options are validated by exec, not by GPU requirement queries.
    io::Json config { { "input", "source" }, { "version", "unused" }, { "compressLevel", "unused" },
        { "highPrecision", "unused" }, { "enableMortonSort", "unused" } };
    for (const auto extension : { ".ply", ".spz", ".uspz", ".splat", ".esz", ".SOG" }) {
        config["output"] = std::string("output") + extension;
        require(
            task.requires_gpu(config, context) == (std::string_view(extension) == ".SOG"),
            "GPU query parsed encoding options or misclassified an output format"
        );
    }
    context.set(
        { { "output", "bundle" } },
        std::vector<pipeline::SingleFile> { { "metadata.sog", std::string("metadata") }, { "data.esz", source } }
    );
    config["input"] = "bundle";
    config["output"] = "bundle-directory";
    require(!task.requires_gpu(config, context), "Text bundle entries must not require GPU encoding");
    context.set(
        { { "output", "bundle" } }, std::vector<pipeline::SingleFile> { { "data.esz", source }, { "data.SOG", source } }
    );
    require(task.requires_gpu(config, context), "GPU query missed a SOG entry in a mixed bundle");
}
static_assert(voxel::ValidBrickSize<4> && voxel::ValidBrickSize<12> && voxel::ValidBrickSize<32>);
static_assert(!voxel::ValidBrickSize<0> && !voxel::ValidBrickSize<6>);
template<uint32_t Side>
    requires voxel::ValidBrickSize<Side>
void brick_size_contract() {
    using Map = voxel::BrickMap<Side>;
    constexpr int32_t edge = Map::block_side;
    const Eigen::Vector3i dims = Eigen::Vector3i::Constant(edge + 1);
    Map map(dims);
    std::array<typename Map::Masks, 8> source;
    for (size_t i = 0; i < source.size(); ++i) {
        for (size_t j = 0; j < source[i].size(); ++j) {
            source[i][j] = i == 7 ? voxel::FULL_BLOCK : uint64_t { 1 } << ((i + j) % 64);
        }
    }
    map.assign_bricks(
        source.size(), [](size_t i) { return static_cast<uint32_t>(i); },
        [&](size_t i) -> const typename Map::Masks& { return source[i]; }
    );
    uint64_t voxels = 0;
    size_t visited = 0;
    map.for_each_block(0, [&](Eigen::Vector3i p, uint64_t bits) {
        require((p.array() >= 0).all() && (p.array() < dims.array()).all(), "Brick traversal visited padding");
        const auto id = p.x() / edge + 2 * (p.y() / edge + 2 * (p.z() / edge));
        const auto local = p.x() % edge + edge * (p.y() % edge + edge * (p.z() % edge));
        require(bits == source[id][local] && map.get(p) == bits, "Brick size changed traversal or addressing");
        voxels += std::popcount(bits);
        ++visited;
    });
    require(
        visited == static_cast<size_t>(dims.prod()) && map.occupied_blocks() == visited && map.voxel_count() == voxels,
        "Brick size changed valid counts"
    );
    map.invert();
    map.set(dims - Eigen::Vector3i::Ones(), 5);
    require(map.voxel_count() == visited * 64 - voxels + 2, "Updating an inverse edge brick changed other voxels");
}
void brick_storage() {
    brick_size_contract<4>();
    brick_size_contract<8>();
    brick_size_contract<12>();
    brick_size_contract<32>();
    voxel::Grid grid({ 20, 20, 20 });
    const std::array<uint32_t, 8> ids { 5, 0, 2, 7, 4, 1, 3, 6 };
    std::array<voxel::Grid::Storage::Masks, 8> bricks;
    for (size_t i = 0; i < bricks.size(); ++i) {
        for (uint32_t j = 0; j < 64; ++j) {
            bricks[i][j] = uint64_t { 1 } << j;
        }
    }
    // The last brick has just one valid block. Its padding must not affect
    // uniform compression, traversal, or counting.
    bricks[7][0] = voxel::FULL_BLOCK;
    grid.masks.assign_bricks(
        ids.size(), [&](size_t i) { return ids[i]; },
        [&](size_t i) -> const voxel::Grid::Storage::Masks& { return bricks[ids[i]]; }
    );
    std::array<uint64_t, 125> expected;
    for (uint32_t i = 0; i < expected.size(); ++i) {
        const auto p = grid.block_point(i);
        const auto brick = p.x() / 4 + 2 * (p.y() / 4) + 4 * (p.z() / 4);
        expected[i] = bricks[brick][(p.x() % 4) + 4 * (p.y() % 4) + 16 * (p.z() % 4)];
    }
    const auto check = [&](const voxel::Grid& actual, uint64_t flip) {
        uint64_t voxels = 0;
        std::vector<uint32_t> active;
        for (uint32_t i = 0; i < expected.size(); ++i) {
            const auto bits = expected[i] ^ flip;
            require(actual.mask(i) == bits, "Brick directory returned the wrong pool slot");
            voxels += std::popcount(bits);
            if (bits) {
                active.push_back(i);
            }
        }
        require(
            actual.active_blocks() == active && actual.voxel_count() == voxels,
            "Partial brick traversal or ordering differs"
        );
    };
    check(grid, 0);
    for (uint32_t i = 0; i < expected.size(); ++i) {
        const auto p = grid.block_point(i);
        if (p.y() < 4 && p.z() < 4) {
            expected[i] = p.x() < 4 ? 0 : voxel::FULL_BLOCK;
            grid.set_mask(i, expected[i]);
        }
    }
    check(grid, 0);
    auto inverse = grid.inverted();
    check(inverse, voxel::FULL_BLOCK);
    inverse.masks.set({ 4, 4, 4 }, 13);
    require(grid.masks.get({ 4, 4, 4 }) == voxel::FULL_BLOCK, "Mutating an inverted copy changed its source");
    const auto crop = inverse.crop({ 1, 1, 1 }, { 5, 5, 5 }, true);
    for (uint32_t i = 0; i < crop.block_count(); ++i) {
        require(
            crop.mask(i) == ~inverse.masks.get(crop.block_point(i) + Eigen::Vector3i::Ones()),
            "Unaligned inverted brick crop differs"
        );
    }
    const auto solid = voxel::unite(grid, grid.inverted());
    require(
        solid.voxel_count() == expected.size() * 64 && solid.inverted().masks.empty(),
        "Uniform edge brick union differs"
    );
}
void filter_neighborhoods() {
    std::mt19937_64 random(0x8193);
    for (const Eigen::Vector3i dimensions :
        { Eigen::Vector3i { 4, 4, 4 }, Eigen::Vector3i { 8, 12, 16 }, Eigen::Vector3i { 12, 8, 4 } }) {
        for (bool inverted : { false, true }) {
            voxel::Grid grid(dimensions);
            for (uint32_t index = 0; index < grid.block_count(); ++index) {
                grid.set_mask(index, index % 7 == 0 ? 0 : index % 7 == 1 ? voxel::FULL_BLOCK
                                                                         : random());
            }
            if (inverted) {
                grid = grid.inverted();
            }
            const auto filtered = voxel::filter_blocks(grid);
            for (int32_t z = 0; z < dimensions[2]; ++z) {
                for (int32_t y = 0; y < dimensions[1]; ++y) {
                    for (int32_t x = 0; x < dimensions[0]; ++x) {
                        const Eigen::Vector3i p { x, y, z };
                        const auto bits = grid.mask(grid.block_index({ x / 4, y / 4, z / 4 }));
                        int32_t neighbors = 0;
                        for (int32_t axis = 0; axis < 3; ++axis) {
                            auto neighbor = p;
                            --neighbor[axis];
                            neighbors += grid.get(neighbor);
                            neighbor[axis] += 2;
                            neighbors += grid.get(neighbor);
                        }
                        const bool expected =
                            bits == voxel::FULL_BLOCK || (bits != 0 && (grid.get(p) ? neighbors != 0 : neighbors == 6));
                        require(
                            filtered.get(p) == expected, "Blockwise filtering changed a scalar six-neighbor decision"
                        );
                    }
                }
            }
        }
    }
    voxel::Grid shell({ 12, 12, 12 });
    const Eigen::Vector3i center { 4, 4, 4 };
    for (int32_t axis = 0; axis < 3; ++axis) {
        auto p = center;
        --p[axis];
        shell.set(p);
        p[axis] += 2;
        shell.set(p);
    }
    const auto filtered = voxel::filter_blocks(shell);
    require(
        filtered.get(center) && filtered.voxel_count() == 1, "Cross-face hole filling must use the original neighbors"
    );
}
} // namespace
int main() {
    const auto directory =
        std::filesystem::temp_directory_path() /
        ("splat-transform-tests-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(directory);
    struct Cleanup {
        std::filesystem::path path;
        ~Cleanup() {
            std::error_code error;
            std::filesystem::remove_all(this->path, error);
        }
    } cleanup { directory };
    try {
        const pipeline::PathResolver paths;
        require(paths.resolve("").empty(), "Resolving an empty path must preserve it");
        const auto expected = paths.work_dir() / R"(a\b)" / "c" / "e";
        require(
            paths.resolve(R"(a\b//./c/d/../e)").native() == expected.native(),
            "Resolved paths must use normalized native spelling"
        );
        brick_storage();
        filter_neighborhoods();
        splat::Splat points(16, 3);
        for (size_t i = 0; i < points.size(); ++i) {
            for (size_t a = 0; a < 3; ++a) {
                points.gaussians[i].attribute(a) = static_cast<float>(std::sin((i + 1) * (a + 1)));
                points.gaussians[i].attribute(splat::ScaleX + a) = 0.125f;
                points.gaussians[i].attribute(splat::Red + a) = static_cast<float>((i + a) % 8) / 8;
            }
            points.gaussians[i].attribute(splat::Alpha) = 0.75f;
            points.gaussians[i].attribute(splat::QuatW) = 1;
            for (size_t c = 0; c < points.sh_count(); ++c) {
                points.gaussians[i].attribute(splat::ShOffset + c) = static_cast<float>(std::sin(i + c) * 0.1);
            }
        }
        write_gpu_requirements();
        write_options(directory, points);
        sh_quantization_options(directory);
        io::write_splat(directory / "input.ply", points, { .enable_morton_sort = false });
        for (const std::string extension : { "ply", "spz", "uspz", "splat", "esz" }) {
            const auto path = directory / ("roundtrip." + extension);
            io::write_splat(path, points, { .enable_morton_sort = false });
            const auto decoded = io::read_splat(path);
            require(decoded.size() == points.size(), "Format roundtrip lost splats");
            require(decoded.sh_degree == (extension == "splat" ? 0u : 3u), "Format roundtrip lost SH bands");
            for (size_t i = 0; i < points.size(); ++i) {
                for (size_t a = 0; a < 3; ++a) {
                    require(
                        std::abs(decoded.gaussians[i].attribute(a) - points.gaussians[i].attribute(a)) < 0.001,
                        "Position quantization exceeded format tolerance"
                    );
                }
            }
        }
        io::write_splat(directory / "v4.spz", points, { .version = 4, .enable_morton_sort = false });
        require(io::read_splat(directory / "v4.spz").size() == points.size(), "SPZ v4 roundtrip failed");
        io::write_splat(directory / "high.esz", points, { .high_precision = true, .enable_morton_sort = false });
        const auto high = io::read_splat(directory / "high.esz");
        for (size_t i = 0; i < points.size(); ++i) {
            require(high.gaussians[i].mean.x() == points.gaussians[i].mean.x(), "High precision ESZ positions changed");
        }
        auto without_sh = points;
        without_sh.limit_sh_degree(0);
        io::write_splat(directory / "cpu.sog", without_sh, { .enable_morton_sort = false });
        require(io::read_splat(directory / "cpu.sog").size() == points.size(), "SH0 SOG requires no Vulkan runtime");
        {
            splat::Splat rotations(3, 0);
            const std::array<float, 4> quaternion { 0.25f, -0.5f, 0.5f, -0.25f };
            for (size_t i = 0; i < rotations.size(); ++i) {
                for (size_t a = 0; a < 3; ++a) {
                    rotations.gaussians[i].attribute(splat::ScaleX + a) = 1;
                }
                rotations.gaussians[i].attribute(splat::Alpha) = 0.5f;
                for (size_t c = 0; c < 4; ++c) {
                    rotations.gaussians[i].attribute(splat::QuatX + c) = i == 2 ? 0 : quaternion[c] * (i == 0 ? 1 : -1);
                }
            }
            io::write_splat(directory / "rotations.ply", rotations, { .enable_morton_sort = false });
            const auto normalized = io::read_splat(directory / "rotations.ply");
            require(
                normalized.gaussians[0].rotation.w() < 0 && normalized.gaussians[1].rotation.w() > 0,
                "Input normalization changed quaternion signs"
            );
            require(
                std::abs(normalized.gaussians[0].rotation.norm() - 1) < 1e-6f,
                "Input normalization did not produce a unit quaternion"
            );
            require(
                normalized.gaussians[0].rotation.angularDistance(normalized.gaussians[1].rotation) < 1e-6f,
                "Equivalent quaternion signs changed rotation"
            );
            for (size_t c = splat::QuatX; c <= splat::QuatW; ++c) {
                require(
                    normalized.gaussians[0].attribute(c) == -normalized.gaussians[1].attribute(c),
                    "Input normalization changed quaternion component signs"
                );
                require(
                    normalized.gaussians[2].attribute(c) == 0, "Zero quaternion changed during input normalization"
                );
            }
            io::write_splat(directory / "rotations.splat", normalized, { .enable_morton_sort = false });
            const auto encoded = io::read_bytes(directory / "rotations.splat");
            constexpr std::array<std::byte, 4> EXPECTED { std::byte { 168 }, std::byte { 88 }, std::byte { 209 },
                std::byte { 47 } };
            for (size_t c = 0; c < 4; ++c) {
                require(
                    encoded[28 + c] == EXPECTED[c] && encoded[60 + c] == EXPECTED[c],
                    "Quaternion quantization differs from the legacy sign convention"
                );
                require(
                    encoded[92 + c] == std::byte { 128 },
                    "Zero quaternion quantization differs from the legacy encoding"
                );
            }
        }
        io::Bytes scores;
        for (size_t i = 0; i < points.size(); ++i) {
            io::append(scores, static_cast<float>(i));
        }
        io::write_bytes(directory / "scores.bin", scores);
        const auto path = [&](const char* name) { return (directory / name).generic_string(); };
        pipeline::run(
            { { "version", 1 },
                { "tasks", io::Json::array(
                               { { { "id", "read" }, { "type", "Read" },
                                     { "config", { { "inputs", io::Json::array({ path("input.ply") }) },
                                                     { "output", "data" } } } },
                                   { { "id", "flex" }, { "type", "FlexLod" },
                                       { "config", { { "input", "data" }, { "output", "filtered" }, { "ratio", 0.25 },
                                                       { "scorePath", path("scores.bin") },
                                                       { "originalIndices", path("indices.bin") } } },
                                       { "release", io::Json::array({ "data" }) } },
                                   { { "id", "write" }, { "type", "Write" },
                                       { "config", { { "input", "filtered" }, { "output", path("filtered.ply") },
                                                       { "enableMortonSort", false } } } } }
                           ) } }
        );
        const auto filtered = io::read_splat(directory / "filtered.ply");
        require(filtered.size() == 4, "FlexLod count differs");
        const auto indices = io::read_bytes(directory / "indices.bin");
        io::ByteReader index_reader(indices);
        for (uint32_t i = 12; i < 16; ++i) {
            require(index_reader.read<uint32_t>() == i, "Short score file was read at the wrong offset");
        }
        voxel::Grid wall({ 12, 12, 12 });
        for (int32_t y = 0; y < 12; ++y) {
            for (int32_t z = 0; z < 12; ++z) {
                wall.set({ 5, y, z });
            }
        }
        auto reachable = voxel::flood(wall.inverted(), { { 0, 0, 0 } });
        require(reachable.voxel_count() == 5 * 12 * 12, "Flood crossed a solid wall");
        wall.set_mask(wall.block_index({ 1, 1, 1 }), 0);
        reachable = voxel::flood(wall.inverted(), { { 0, 0, 0 } });
        require(reachable.get({ 11, 11, 11 }), "Flood failed to cross a block boundary opening");
        voxel::Grid single({ 12, 12, 12 });
        single.set({ 5, 5, 5 });
        require(voxel::filter_blocks(single).voxel_count() == 0, "Isolated voxel was not filtered");
        emeans_workspace_budget();
        emeans_dispatch_size();
        lloyd_submission_size();
        for (const size_t budget : { 32 * 1024 * 1024, 48 * 1024 * 1024 }) {
            const auto schedule = spatial::cluster_schedule(200003, 129, 48, { 128 * 1024 * 1024, 65535, budget });
            const auto bytes =
                (129 + schedule.batch_rows * (schedule.cached_batches + schedule.streaming_slots)) * 49 * sizeof(float);
            require(bytes <= budget, "Clustering schedule exceeded available memory");
            if (budget == 32 * 1024 * 1024) {
                require(
                    schedule.streaming_slots > 0 && schedule.batch_rows < 200003,
                    "Clustering did not schedule streaming input"
                );
            } else {
                require(
                    !schedule.streaming_slots && schedule.cached_batches == 1 && schedule.batch_rows == 200003,
                    "Clustering split input that fits in one device buffer"
                );
            }
            const auto batched = spatial::cluster_schedule(200003, 129, 48, { 128 * 1024 * 1024, 65535, budget }, 8192);
            const auto batched_bytes =
                (129 + batched.batch_rows * (batched.cached_batches + batched.streaming_slots)) * 49 * sizeof(float);
            require(
                batched.batch_rows == 8192 && batched_bytes <= budget,
                "Callback batching exceeded the row or memory budget"
            );
            require(
                (budget == 32 * 1024 * 1024) == (batched.streaming_slots != 0),
                "Callback batching changed cached/streaming budget selection"
            );
        }
        std::cout << "Pipeline, formats, short scores, and voxel topology contracts passed\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
