#include "spatial/cluster_schedule.h"
#include "spatial/emeans_gpu.h"
#include "voxel/grid.h"
#include <gpu/compute.h>
#include <io/file.h>
#include <io/spz.h>
#include <pipeline/runner.h>
#include <pipeline/task.h>
#include <pipeline/tasks/write.h>
#include <voxel/voxel.h>
#include <storage/tiered_cache.h>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <limits>
#include <numeric>
#include <random>
#include <sstream>
#include <string>
#include <string_view>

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
            const auto expected_path = directory / "expected-options.spz";
            io::SpzFile(version, level ? level : 6).write(expected_path, source, indices);
            require(
                io::read_bytes(path) == io::read_bytes(expected_path),
                "Pipeline lost SPZ version, compression level, or row order"
            );
        }
    }
}
void sh_quantization_options(const std::filesystem::path& directory) {
    auto source = std::make_shared<splat::Splat>(1, 4);
    source->set_scale(0, Eigen::Vector3f::Ones());
    constexpr std::array<float, 3> rgb { 13.0f / 128, -13.0f / 128, 1.0f };
    for (size_t c = 0; c < source->sh_count(); ++c) {
        source->set_attribute(0, splat::ShOffset + c, rgb[c % 3]);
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
                decoded.attribute(0, splat::ShOffset + c) == expected[c % 3] / 128.0f,
                "Wrong quantization for SH band or channel"
            );
        }
        if (version == 4) {
            config["shBits"] = { 9, 0, 6, 8 };
            task.exec(config, context);
            const auto explicit_fourth = io::read_splat(path);
            require(explicit_fourth.attribute(0, splat::ShOffset + 45) == rgb[0], "SPZ v4 ignored the fourth SH bit count");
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
void equal_splat_chunks(const splat::Splat& left, const splat::Splat& right, const char* message) {
    require(left.size() == right.size() && left.sh_degree == right.sh_degree, message);
    for (size_t page = 0; page < left.page_count(); ++page) {
        const auto a = left.pin_read_chunk(page);
        const auto b = right.pin_read_chunk(page);
        for (size_t row = 0; row < a.count(); ++row) {
            for (size_t c = 0; c < left.attribute_count(); ++c) {
                require(
                    std::bit_cast<uint32_t>(a.attribute(row, c)) == std::bit_cast<uint32_t>(b.attribute(row, c)),
                    message
                );
            }
        }
    }
}
void out_of_core_low_memory_pipeline(const std::filesystem::path& directory) {
    constexpr size_t COUNT = 152000; // > 150,000 SH3 splats (~35.9 MB raw > 8 MB limit; 3 pages)
    constexpr size_t INLIERS = 151000;
    const auto ooc_dir = directory / "ooc";
    std::filesystem::create_directories(ooc_dir);
    const auto input_path = ooc_dir / "scene.ply";
    const auto modify_path = ooc_dir / "modify.json";

    {
        splat::Splat cloud(COUNT, 3);
        const Eigen::Quaternionf base_rot =
            Eigen::Quaternionf(Eigen::AngleAxisf(0.35f, Eigen::Vector3f(1, 2, 3).normalized())).normalized();
        for (size_t page = 0; page < cloud.page_count(); ++page) {
            auto chunk = cloud.pin_write_chunk(page, splat::ColAll, true);
            const auto x = chunk.x(), y = chunk.y(), z = chunk.z(), alpha = chunk.alpha();
            const auto sx = chunk.scale_x(), sy = chunk.scale_y(), sz = chunk.scale_z();
            const auto qx = chunk.quat_x(), qy = chunk.quat_y(), qz = chunk.quat_z(), qw = chunk.quat_w();
            const auto r = chunk.red(), g = chunk.green(), b = chunk.blue();
            for (size_t local = 0; local < chunk.count(); ++local) {
                const size_t i = chunk.start_row() + local;
                if (i < INLIERS) {
                    x[local] = static_cast<float>(static_cast<int32_t>(i % 37) - 18) * 0.08f;
                    y[local] = static_cast<float>(static_cast<int32_t>((i / 37) % 37) - 18) * 0.08f;
                    z[local] = static_cast<float>(static_cast<int32_t>((i / 1369) % 37) - 18) * 0.08f;
                } else {
                    x[local] = 25.0f + static_cast<float>(i - INLIERS) * 0.01f;
                    y[local] = 0.0f;
                    z[local] = 0.0f;
                }
                sx[local] = 0.04f;
                sy[local] = 0.03f;
                sz[local] = 0.05f;
                qx[local] = base_rot.x();
                qy[local] = base_rot.y();
                qz[local] = base_rot.z();
                qw[local] = base_rot.w();
                alpha[local] = 0.6f + 0.075f * static_cast<float>(i % 5);
                r[local] = 0.25f + static_cast<float>(i % 7) * 0.0625f;
                g[local] = 0.25f + static_cast<float>((i + 2) % 7) * 0.0625f;
                b[local] = 0.25f + static_cast<float>((i + 4) % 7) * 0.0625f;
                const auto sh = chunk.sh_row(local);
                for (size_t c = 0; c < sh.size(); ++c) {
                    sh[c] = static_cast<float>(static_cast<int32_t>((i * 5 + c * 3) % 31) - 15) * 0.005f;
                }
            }
        }
        io::write_splat(input_path, cloud, { .enable_morton_sort = false });
    }

    save_json(
        modify_path,
        { { "transform", { 1, 0, 0, 0.25, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 } },
            { "deletedIndices", { 1 } } } // Bit 0 deletes row 0, leaving INLIERS - 1 = 150,999 inliers.
    );

    const auto run_budgeted = [&](const std::filesystem::path& out_dir, const std::filesystem::path& cache_dir,
                                  const char* memory_limit) {
        std::filesystem::create_directories(out_dir);
        std::filesystem::create_directories(cache_dir);
        const auto out = [&](const char* name) { return (out_dir / name).generic_string(); };
        const io::Json levels = io::Json::array(
            { { { "precision", 1.0 }, { "scaleBoost", 1.0 } }, { { "precision", 0.25 }, { "scaleBoost", 1.01 } } }
        );
        pipeline::run(
            { { "version", 1 },
                { "memoryLimit", memory_limit },
                { "cacheDir", cache_dir.generic_string() },
                { "tasks",
                    io::Json::array(
                        { { { "id", "read" }, { "type", "Read" },
                              { "config",
                                  { { "inputs", io::Json::array({ input_path.generic_string() }) },
                                      { "output", "source" } } } },
                            { { "id", "modify" }, { "type", "Modify" },
                                { "config",
                                    { { "input", "source" }, { "output", "source" },
                                        { "modifyPaths", io::Json::array({ modify_path.generic_string() }) } } } },
                            { { "id", "filter" }, { "type", "Filter" },
                                { "config",
                                    { { "input", "source" }, { "output", "filtered" }, { "mode", "box" },
                                        { "box",
                                            { { "min", { -5, -5, -5 } }, { "max", { 5, 5, 5 } } } } } },
                                { "release", io::Json::array({ "source" }) } },
                            { { "id", "write-ply" }, { "type", "Write" },
                                { "config",
                                    { { "input", "filtered" }, { "output", out("filtered.ply") },
                                        { "enableMortonSort", false } } } },
                            { { "id", "write-spz" }, { "type", "Write" },
                                { "config",
                                    { { "input", "filtered" }, { "output", out("filtered.spz") }, { "version", 3 },
                                        { "compressLevel", 1 }, { "enableMortonSort", false } } } },
                            { { "id", "write-esz" }, { "type", "Write" },
                                { "config",
                                    { { "input", "filtered" }, { "output", out("filtered.esz") },
                                        { "highPrecision", true }, { "enableMortonSort", false } } } },
                            { { "id", "auto-lod" }, { "type", "AutoLod" },
                                { "config",
                                    { { "input", "filtered" }, { "output", "auto_lod" }, { "ratio", 0.5 },
                                        { "backend", "gpu" } } } },
                            { { "id", "write-auto-lod" }, { "type", "Write" },
                                { "config",
                                    { { "input", "auto_lod" }, { "output", out("auto_lod.ply") },
                                        { "enableMortonSort", false } } },
                                { "release", io::Json::array({ "auto_lod" }) } },
                            { { "id", "chunk-lod" }, { "type", "AutoChunkLod" },
                                { "config",
                                    { { "input", "filtered" }, { "output", "chunk_lod" }, { "type", "esz" },
                                        { "backend", "gpu" }, { "maxChunkCounts", 50000 }, { "levels", levels } } },
                                { "release", io::Json::array({ "filtered" }) } },
                            { { "id", "write-chunk-lod" }, { "type", "Write" },
                                { "config",
                                    { { "input", "chunk_lod" }, { "output", out("chunk_lod") },
                                        { "highPrecision", true }, { "enableMortonSort", false } } } },
                            { { "id", "extract-l1" }, { "type", "ExtractLodLevel" },
                                { "config",
                                    { { "input", "chunk_lod" }, { "output", "level1" }, { "level", 1 } } },
                                { "release", io::Json::array({ "chunk_lod" }) } },
                            { { "id", "voxel" }, { "type", "Voxel" },
                                { "config",
                                    { { "input", "level1" }, { "output", out("voxel") }, { "backend", "cpu" },
                                        { "voxelResolution", 0.25 }, { "opacityCutoff", 0.1 },
                                        { "filterCluster", false }, { "autoDenseBox", false } } } },
                            { { "id", "drop-sh" }, { "type", "Modify" },
                                { "config",
                                    { { "input", "level1" }, { "output", "level1_sh0" }, { "maxShDegree", 0 } } },
                                { "release", io::Json::array({ "level1" }) } },
                            { { "id", "write-sog" }, { "type", "Write" },
                                { "config",
                                    { { "input", "level1_sh0" }, { "output", out("level1.sog") },
                                        { "enableMortonSort", false } } },
                                { "release", io::Json::array({ "level1_sh0" }) } } }
                    ) } }
        );
        require(
            std::filesystem::exists(cache_dir) && std::filesystem::is_empty(cache_dir),
            "Out-of-core pipeline left temporary files in cacheDir after pipeline::run returned"
        );
    };

    const auto out_low = ooc_dir / "out-8mb";
    const auto out_high = ooc_dir / "out-1gb";
    const auto cache_low = ooc_dir / "cache-8mb";
    const auto cache_high = ooc_dir / "cache-1gb";
    run_budgeted(out_low, cache_low, "8MB");
    run_budgeted(out_high, cache_high, "1GB");

    for (const char* file : { "filtered.ply", "filtered.spz", "filtered.esz", "auto_lod.ply", "level1.sog" }) {
        equal_splat_chunks(
            io::read_splat(out_low / file), io::read_splat(out_high / file),
            "8MB out-of-core pipeline output differed from 1GB budget run"
        );
    }
    const auto filtered_check = io::read_splat(out_low / "filtered.ply");
    require(
        filtered_check.size() == INLIERS - 1 && filtered_check.sh_degree == 3,
        "Out-of-core Filter/Modify changed inlier count or SH degree"
    );
    const auto meta_low = io::read_json(out_low / "chunk_lod/lod-meta.json");
    const auto meta_high = io::read_json(out_high / "chunk_lod/lod-meta.json");
    require(meta_low == meta_high, "8MB out-of-core AutoChunkLod metadata differed from 1GB budget run");
    for (const auto& name : meta_low.at("files")) {
        const auto rel = name.get<std::filesystem::path>();
        equal_splat_chunks(
            io::read_splat(out_low / "chunk_lod" / rel), io::read_splat(out_high / "chunk_lod" / rel),
            "8MB out-of-core AutoChunkLod chunk differed from 1GB budget run"
        );
    }
    const auto voxel_meta_low = io::read_json(out_low / "voxel/voxel-meta.json");
    const auto voxel_meta_high = io::read_json(out_high / "voxel/voxel-meta.json");
    require(voxel_meta_low == voxel_meta_high, "8MB out-of-core Voxel metadata differed from 1GB budget run");
    for (const auto& name : voxel_meta_low.at("files")) {
        const auto rel = name.get<std::filesystem::path>();
        require(
            io::read_bytes(out_low / "voxel" / rel) == io::read_bytes(out_high / "voxel" / rel),
            "8MB out-of-core Voxel binary differed from 1GB budget run"
        );
    }

    // Directly observe TieredCacheStats and session_dir lifecycle under an 8 MiB budget.
    const auto cache_obs = ooc_dir / "cache-observed";
    const auto out_obs = ooc_dir / "out-observed";
    std::filesystem::create_directories(cache_obs);
    std::filesystem::create_directories(out_obs);
    constexpr uint64_t BUDGET_8MIB = 8ull * 1024ull * 1024ull;
    storage::TieredCacheStats final_stats {};
    std::filesystem::path observed_session_dir;
    {
        auto low_cache = std::make_shared<storage::TieredCache>(
            storage::TieredCacheConfig { BUDGET_8MIB, cache_obs }
        );
        storage::ScopedCacheScope scope(low_cache);
        pipeline::TaskContext context;
        const auto run_step = [&](std::string_view type, const io::Json& config,
                                  const io::Json& release = io::Json::array()) {
            context.begin_task(release);
            pipeline::create_task(type)->exec(config, context);
            context.finish_task();
        };
        run_step(
            "Read",
            { { "inputs", io::Json::array({ input_path.generic_string() }) }, { "output", "source" } }
        );
        run_step(
            "Filter",
            { { "input", "source" }, { "output", "filtered" }, { "mode", "box" },
                { "box", { { "min", { -5, -5, -5 } }, { "max", { 5, 5, 5 } } } } },
            io::Json::array({ "source" })
        );
        observed_session_dir = low_cache->scratch().directory();
        require(
            !observed_session_dir.empty() && std::filesystem::exists(observed_session_dir) &&
                std::filesystem::equivalent(observed_session_dir.parent_path(), cache_obs),
            "ScratchStore did not create an isolated session subdirectory inside custom cacheDir"
        );
        run_step(
            "Write",
            { { "input", "filtered" }, { "output", (out_obs / "filtered.ply").generic_string() },
                { "enableMortonSort", false } }
        );
        run_step(
            "Write",
            { { "input", "filtered" }, { "output", (out_obs / "filtered.spz").generic_string() }, { "version", 3 },
                { "compressLevel", 1 }, { "enableMortonSort", false } }
        );
        run_step(
            "Modify",
            { { "input", "filtered" }, { "output", "filtered_sh0" }, { "maxShDegree", 0 } },
            io::Json::array({ "filtered" })
        );
        run_step(
            "Write",
            { { "input", "filtered_sh0" }, { "output", (out_obs / "filtered.sog").generic_string() },
                { "enableMortonSort", false } }
        );
        const auto live_stats = low_cache->stats();
        require(
            live_stats.l1_resident_bytes <= BUDGET_8MIB,
            "Live L1 resident bytes exceeded the 8 MiB memory budget"
        );
        run_step(
            "Voxel",
            { { "input", "filtered_sh0" }, { "output", (out_obs / "voxel").generic_string() }, { "backend", "cpu" },
                { "voxelResolution", 0.25 }, { "opacityCutoff", 0.1 }, { "filterCluster", false },
                { "autoDenseBox", false } },
            io::Json::array({ "filtered_sh0" })
        );
        final_stats = low_cache->stats();
        require(
            final_stats.page_evictions > 0 && final_stats.l2_bytes_written > 0,
            "8 MiB budget workload did not spill pages to L2 disk cache"
        );
        require(
            final_stats.page_fault_reads > 0 && final_stats.l2_bytes_read > 0,
            "8 MiB budget workload did not read spilled pages back from L2 disk cache"
        );
        require(
            final_stats.l1_resident_bytes <= BUDGET_8MIB,
            "L1 resident bytes exceeded the 8 MiB memory budget"
        );
        std::cout << "Out-of-core 8MiB live stats: limit=" << live_stats.memory_limit_bytes
                  << " l1_live=" << live_stats.l1_resident_bytes << " l1_after_release=" << final_stats.l1_resident_bytes
                  << " evictions=" << final_stats.page_evictions << " l2_written=" << final_stats.l2_bytes_written
                  << " faults=" << final_stats.page_fault_reads << " l2_read=" << final_stats.l2_bytes_read << '\n';
    }
    require(
        !std::filesystem::exists(observed_session_dir) && std::filesystem::exists(cache_obs) &&
            std::filesystem::is_empty(cache_obs),
        "ScopedCacheScope teardown left session subfolder or temp files in cacheDir"
    );

    // Also verify default (omitted) cacheDir creates a self-created subfolder under OS temp dir and cleans it up.
    std::filesystem::path default_session_dir;
    {
        auto default_cache = std::make_shared<storage::TieredCache>(
            storage::TieredCacheConfig { BUDGET_8MIB, {} }
        );
        storage::ScopedCacheScope scope(default_cache);
        auto loaded = io::read_splat(input_path);
        require(loaded.size() == COUNT, "Default cacheDir spill read changed splat count");
        default_session_dir = default_cache->scratch().directory();
        require(
            !default_session_dir.empty() && std::filesystem::exists(default_session_dir) &&
                std::filesystem::equivalent(default_session_dir.parent_path(), std::filesystem::temp_directory_path()),
            "Default cacheDir did not create a session subfolder under OS temp directory"
        );
    }
    require(
        !std::filesystem::exists(default_session_dir),
        "Default OS temp session cache subfolder was not cleaned up on teardown"
    );

    // Verify "memoryLimit": 0 runs pure in-memory with zero evictions and zero temp cache files.
    const auto cache_unlimited = ooc_dir / "cache-unlimited";
    const auto out_unlimited = ooc_dir / "out-unlimited";
    std::filesystem::create_directories(cache_unlimited);
    std::filesystem::create_directories(out_unlimited);
    pipeline::run(
        { { "version", 1 },
            { "memoryLimit", 0 },
            { "cacheDir", cache_unlimited.generic_string() },
            { "tasks",
                io::Json::array(
                    { { { "id", "read" }, { "type", "Read" },
                          { "config",
                              { { "inputs", io::Json::array({ input_path.generic_string() }) },
                                  { "output", "source" } } } },
                        { { "id", "modify" }, { "type", "Modify" },
                            { "config",
                                { { "input", "source" }, { "output", "source" },
                                    { "modifyPaths", io::Json::array({ modify_path.generic_string() }) } } } },
                        { { "id", "filter" }, { "type", "Filter" },
                            { "config",
                                { { "input", "source" }, { "output", "filtered" }, { "mode", "box" },
                                    { "box", { { "min", { -5, -5, -5 } }, { "max", { 5, 5, 5 } } } } } },
                            { "release", io::Json::array({ "source" }) } },
                        { { "id", "write" }, { "type", "Write" },
                            { "config",
                                { { "input", "filtered" }, { "output", (out_unlimited / "filtered.ply").generic_string() },
                                    { "enableMortonSort", false } } },
                            { "release", io::Json::array({ "filtered" }) } } }
                ) } }
    );
    equal_splat_chunks(
        io::read_splat(out_unlimited / "filtered.ply"), io::read_splat(out_low / "filtered.ply"),
        "memoryLimit=0 pure in-memory pipeline differed from 8MB out-of-core run"
    );
    require(
        std::filesystem::is_empty(cache_unlimited),
        "memoryLimit=0 pipeline unexpectedly created files inside cacheDir"
    );
    {
        auto unlimited_cache = std::make_shared<storage::TieredCache>(
            storage::TieredCacheConfig { 0, cache_unlimited }
        );
        require(unlimited_cache->budget().is_unlimited(), "memoryLimit=0 cache did not report is_unlimited()");
        storage::ScopedCacheScope scope(unlimited_cache);
        auto loaded = io::read_splat(input_path);
        unlimited_cache->evict_bytes(1024ULL * 1024 * 1024);
        const auto ustats = unlimited_cache->stats();
        require(
            ustats.memory_limit_bytes == 0 && ustats.page_evictions == 0 && ustats.l2_bytes_written == 0 &&
                !unlimited_cache->scratch().has_backing_file(),
            "memoryLimit=0 pure in-memory cache unexpectedly spilled to disk"
        );
    }

    std::cout << "Out-of-core 8MiB pipeline passed: limit=" << final_stats.memory_limit_bytes
              << " l1_resident=" << final_stats.l1_resident_bytes << " evictions=" << final_stats.page_evictions
              << " l2_written=" << final_stats.l2_bytes_written << " faults=" << final_stats.page_fault_reads
              << " l2_read=" << final_stats.l2_bytes_read << '\n';
}

void auto_lod_adaptive_paths(const std::filesystem::path& directory) {
    const auto validate_reduced_splat = [](const splat::Splat& cloud, float min_alpha, const char* context_msg) {
        for (size_t page = 0; page < cloud.page_count(); ++page) {
            const auto chunk = cloud.pin_read_chunk(page, splat::ColAll, storage::PinHint::Streaming);
            const auto x = chunk.x(), y = chunk.y(), z = chunk.z(), alpha = chunk.alpha();
            const auto sx = chunk.scale_x(), sy = chunk.scale_y(), sz = chunk.scale_z();
            const auto r = chunk.red(), g = chunk.green(), b = chunk.blue();
            for (size_t i = 0; i < chunk.count(); ++i) {
                require(
                    std::isfinite(x[i]) && std::isfinite(y[i]) && std::isfinite(z[i]) &&
                        std::isfinite(sx[i]) && std::isfinite(sy[i]) && std::isfinite(sz[i]) &&
                        sx[i] > 0.0f && sy[i] > 0.0f && sz[i] > 0.0f &&
                        std::isfinite(alpha[i]) && alpha[i] >= min_alpha &&
                        std::isfinite(r[i]) && std::isfinite(g[i]) && std::isfinite(b[i]),
                    context_msg
                );
                for (float coeff : chunk.sh_row(i)) {
                    require(std::isfinite(coeff), context_msg);
                }
            }
        }
    };

    const auto lod_dir = directory / "auto-lod-adaptive";
    std::filesystem::create_directories(lod_dir);

    // 1. Direct Unsplit Fast Path (5,000 SH1 points -> reduced cleanly without block splitting),
    // including scale sanitization and opacity pruning parity with Splat::prepare_lod(), on both CPU and GPU backends.
    {
        constexpr size_t SMALL_COUNT = 5000;
        const auto build_small_cloud = [&]() {
            auto cloud = std::make_shared<splat::Splat>(SMALL_COUNT, 1);
            for (size_t page = 0; page < cloud->page_count(); ++page) {
                auto chunk = cloud->pin_write_chunk(page, splat::ColAll, true);
                const auto x = chunk.x(), y = chunk.y(), z = chunk.z(), alpha = chunk.alpha();
                const auto sx = chunk.scale_x(), sy = chunk.scale_y(), sz = chunk.scale_z();
                const auto qx = chunk.quat_x(), qy = chunk.quat_y(), qz = chunk.quat_z(), qw = chunk.quat_w();
                const auto r = chunk.red(), g = chunk.green(), b = chunk.blue();
                for (size_t local = 0; local < chunk.count(); ++local) {
                    const size_t i = chunk.start_row() + local;
                    x[local] = static_cast<float>(i % 20) * 0.1f;
                    y[local] = static_cast<float>((i / 20) % 25) * 0.1f;
                    z[local] = static_cast<float>(i / 500) * 0.1f;
                    sx[local] = 0.04f;
                    sy[local] = 0.03f;
                    sz[local] = 0.05f;
                    qx[local] = 0.0f;
                    qy[local] = 0.0f;
                    qz[local] = 0.0f;
                    qw[local] = 1.0f;
                    alpha[local] = 0.75f;
                    r[local] = 0.2f + static_cast<float>(i % 5) * 0.1f;
                    g[local] = 0.3f + static_cast<float>((i + 1) % 5) * 0.1f;
                    b[local] = 0.4f + static_cast<float>((i + 2) % 5) * 0.1f;
                    const auto sh = chunk.sh_row(local);
                    for (size_t c = 0; c < sh.size(); ++c) {
                        sh[c] = static_cast<float>(static_cast<int32_t>((i + c) % 9) - 4) * 0.01f;
                    }
                }
            }
            // Inject invalid scales (must sanitize to 1e-6f) and invalid/low opacities (must prune).
            cloud->set_scale(0, { -1.0f, 0.0f, 0.05f });
            cloud->set_scale(1, { std::numeric_limits<float>::quiet_NaN(), 0.03f, 0.05f });
            cloud->set_opacity(2, std::numeric_limits<float>::quiet_NaN());
            cloud->set_opacity(3, 0.001f);
            return cloud;
        };

        for (const char* backend : { "cpu", "gpu" }) {
            pipeline::TaskContext context;
            context.set({ { "output", "src" } }, build_small_cloud());
            auto task = pipeline::create_task("AutoLod");

            const io::Json run_cfg {
                { "input", "src" }, { "output", "out" }, { "ratio", 0.4 }, { "backend", backend }
            };
            require(
                task->requires_gpu(run_cfg, context) == (std::string_view(backend) == "gpu"),
                "AutoLod requires_gpu mismatched explicit backend"
            );

            // Invalid splitNormal must still be validated and rejected on the unsplit fast path.
            bool rejected_bad_normal = false;
            try {
                task->exec(
                    { { "input", "src" },
                        { "output", "src" },
                        { "ratio", 0.4 },
                        { "backend", backend },
                        { "splitNormal", "invalid" } },
                    context
                );
            } catch (const std::exception&) {
                rejected_bad_normal = true;
            }
            require(rejected_bad_normal, "AutoLod failed to validate splitNormal on the unsplit fast path");
            require(
                context.splat_ptr({ { "input", "src" } })->size() == SMALL_COUNT,
                "Invalid splitNormal consumed input resource"
            );

            context.begin_task(io::Json::array({ "src" }));
            task->exec(run_cfg, context);
            context.finish_task();

            const auto& out = *context.splat_ptr({ { "input", "out" } });
            require(out.sh_degree == 1, "AutoLod unsplit fast path changed SH degree");
            require(out.block_counts.empty(), "AutoLod unexpectedly split a 5,000-point cloud");
            require(
                out.size() >= 1500 && out.size() <= 2000,
                "AutoLod unsplit fast path did not reduce 5,000 points to target"
            );
            validate_reduced_splat(
                out, 0.005f, "AutoLod unsplit fast path emitted invalid scale, opacity, or attributes"
            );
        }
    }

    // 2. Tiny cloud (<= 2,000 points) preserves count while sanitizing scales/opacities and bounding box on CPU & GPU.
    for (const char* backend : { "cpu", "gpu" }) {
        auto tiny = std::make_shared<splat::Splat>(128, 0);
        for (size_t i = 0; i < tiny->size(); ++i) {
            tiny->set_mean(i, { static_cast<float>(i) * 0.1f, 0.0f, 0.0f });
            tiny->set_scale(i, { 0.05f, 0.05f, 0.05f });
            tiny->set_opacity(i, 0.8f);
        }
        tiny->set_scale(0, { std::numeric_limits<float>::quiet_NaN(), -1.0f, 0.0f });
        tiny->set_opacity(1, std::numeric_limits<float>::quiet_NaN());

        pipeline::TaskContext context;
        context.set({ { "output", "tiny" } }, tiny);
        context.begin_task(io::Json::array({ "tiny" }));
        pipeline::create_task("AutoLod")->exec(
            { { "input", "tiny" }, { "output", "tiny_out" }, { "ratio", 0.5 }, { "backend", backend } }, context
        );
        context.finish_task();

        const auto& tiny_out = *context.splat_ptr({ { "input", "tiny_out" } });
        require(tiny_out.size() == 128, "AutoLod modified row count for a cloud <= 2,000 points");
        require(!tiny_out.bounding_box.isEmpty(), "AutoLod omitted bounding box on tiny cloud");
        const auto s0 = tiny_out.scale(0);
        require(
            std::isfinite(s0.x()) && std::isfinite(s0.y()) && std::isfinite(s0.z()) &&
                s0.x() > 0.0f && s0.y() > 0.0f && s0.z() > 0.0f,
            "AutoLod did not sanitize invalid scale on tiny cloud"
        );
        require(std::isfinite(tiny_out.opacity(1)), "AutoLod did not sanitize NaN opacity on tiny cloud");
    }

    // 3. Memory/Locality-Bounded Split Fallback Path (> 250,000 points under "64MB" budget with splitNormal="y")
    // across both CPU and GPU backends.
    {
        constexpr size_t LARGE_COUNT = 260000; // > AUTO_LOD_MIN_BLOCK_ROWS (250,000)
        const auto large_path = lod_dir / "large.ply";

        auto build_large_cloud = [&]() {
            auto cloud = std::make_shared<splat::Splat>(LARGE_COUNT, 0);
            for (size_t page = 0; page < cloud->page_count(); ++page) {
                auto chunk = cloud->pin_write_chunk(page, splat::ColAll, true);
                const auto x = chunk.x(), y = chunk.y(), z = chunk.z(), alpha = chunk.alpha();
                const auto sx = chunk.scale_x(), sy = chunk.scale_y(), sz = chunk.scale_z();
                const auto qx = chunk.quat_x(), qy = chunk.quat_y(), qz = chunk.quat_z(), qw = chunk.quat_w();
                const auto r = chunk.red(), g = chunk.green(), b = chunk.blue();
                for (size_t local = 0; local < chunk.count(); ++local) {
                    const size_t i = chunk.start_row() + local;
                    // 100 x 26 x 100 grid spans all 4 XZ quadrants for SplitNormal::Y.
                    x[local] = (static_cast<float>(i % 100) - 49.5f) * 0.1f;
                    z[local] = (static_cast<float>((i / 100) % 100) - 49.5f) * 0.1f;
                    y[local] = (static_cast<float>(i / 10000) - 12.5f) * 0.1f;
                    sx[local] = 0.03f;
                    sy[local] = 0.03f;
                    sz[local] = 0.03f;
                    qx[local] = 0.0f;
                    qy[local] = 0.0f;
                    qz[local] = 0.0f;
                    qw[local] = 1.0f;
                    alpha[local] = 0.75f;
                    r[local] = 0.25f + static_cast<float>(i % 5) * 0.1f;
                    g[local] = 0.30f + static_cast<float>((i + 2) % 5) * 0.1f;
                    b[local] = 0.35f + static_cast<float>((i + 4) % 5) * 0.1f;
                }
            }
            return cloud;
        };

        {
            auto source = build_large_cloud();
            io::write_splat(large_path, *source, { .enable_morton_sort = false });
        }

        const uint64_t limit_64mb = storage::parse_memory_limit_spec("64MB");
        for (const char* backend : { "cpu", "gpu" }) {
            const auto cache_task = lod_dir / (std::string("cache-64mb-task-") + backend);
            const auto cache_pipe = lod_dir / (std::string("cache-64mb-pipe-") + backend);
            const auto out_pipe = lod_dir / (std::string("large_reduced_") + backend + ".ply");
            std::filesystem::create_directories(cache_task);
            std::filesystem::create_directories(cache_pipe);

            // Direct AutoLodTask execution under a 64MB ScopedCacheScope verifies block splitting explicitly.
            {
                storage::ScopedCacheScope scope(storage::TieredCacheConfig { limit_64mb, cache_task });
                pipeline::TaskContext context;
                context.set({ { "output", "large" } }, build_large_cloud());
                context.begin_task(io::Json::array({ "large" }));
                pipeline::create_task("AutoLod")->exec(
                    { { "input", "large" },
                        { "output", "reduced" },
                        { "ratio", 0.5 },
                        { "splitNormal", "y" },
                        { "backend", backend } },
                    context
                );
                context.finish_task();

                const auto& reduced = *context.splat_ptr({ { "input", "reduced" } });
                require(
                    reduced.block_counts.size() > 1,
                    "AutoLod did not enter the split fallback path for > 250,000 points under 64MB budget"
                );
                const size_t block_sum =
                    std::accumulate(reduced.block_counts.begin(), reduced.block_counts.end(), size_t { 0 });
                require(block_sum == reduced.size(), "AutoLod split fallback block_counts did not sum to result size");
                require(
                    reduced.size() >= 120000 && reduced.size() <= 130000,
                    "AutoLod split fallback did not reduce > 250,000 points to 50% target"
                );
                validate_reduced_splat(
                    reduced, 0.005f, "AutoLod split fallback emitted invalid scale, opacity, or attributes"
                );
            }
            require(
                std::filesystem::exists(cache_task) && std::filesystem::is_empty(cache_task),
                "64MB AutoLod task run left temporary files in cacheDir"
            );

            // End-to-end pipeline::run with "memoryLimit": "64MB", "backend": backend, and "splitNormal": "y".
            pipeline::run(
                { { "version", 1 },
                    { "backend", backend },
                    { "memoryLimit", "64MB" },
                    { "cacheDir", cache_pipe.generic_string() },
                    { "tasks",
                        io::Json::array(
                            { { { "id", "read" }, { "type", "Read" },
                                  { "config",
                                      { { "inputs", io::Json::array({ large_path.generic_string() }) },
                                          { "output", "large" } } } },
                                { { "id", "auto-lod" }, { "type", "AutoLod" },
                                    { "config",
                                        { { "input", "large" }, { "output", "reduced" }, { "ratio", 0.5 },
                                            { "splitNormal", "y" } } },
                                    { "release", io::Json::array({ "large" }) } },
                                { { "id", "write" }, { "type", "Write" },
                                    { "config",
                                        { { "input", "reduced" }, { "output", out_pipe.generic_string() },
                                            { "enableMortonSort", false } } },
                                    { "release", io::Json::array({ "reduced" }) } } }
                        ) } }
            );
            require(
                std::filesystem::exists(cache_pipe) && std::filesystem::is_empty(cache_pipe),
                "64MB AutoLod pipeline::run left temporary files in cacheDir"
            );
            const auto decoded = io::read_splat(out_pipe);
            require(
                decoded.size() >= 120000 && decoded.size() <= 130000 && decoded.sh_degree == 0,
                "64MB AutoLod pipeline::run produced unexpected count or SH degree"
            );
            validate_reduced_splat(decoded, 0.0049f, "64MB AutoLod pipeline::run wrote invalid Gaussian attributes");
        }
    }
}

void chunk_bundle_write_l1_prepin(const std::filesystem::path& directory) {
    const auto prepin_dir = directory / "chunk-write-prepin";
    std::filesystem::create_directories(prepin_dir);

    // 1. Direct TieredCache::try_claim_prepin budget, concurrency cap (75%), reservation interaction, and RAII moves.
    {
        const auto cache_claim_dir = prepin_dir / "cache-claim";
        std::filesystem::create_directories(cache_claim_dir);
        constexpr uint64_t MIB = 1024ULL * 1024ULL;
        storage::TieredCache bounded(storage::TieredCacheConfig { 100 * MIB, cache_claim_dir });

        require(static_cast<bool>(bounded.try_claim_prepin(0, 64 * MIB)), "Zero-byte prepin claim must succeed");
        require(
            !bounded.try_claim_prepin(80 * MIB, 0),
            "Prepin claim exceeding 75% max_pinned_pool must fail"
        );

        auto c1 = bounded.try_claim_prepin(30 * MIB, 64 * MIB);
        require(static_cast<bool>(c1) && c1.bytes() == 30 * MIB, "30 MiB + 64 MiB extra within 100 MiB must succeed");
        require(
            !bounded.try_claim_prepin(10 * MIB, 64 * MIB),
            "Concurrent prepin claim violating extra_working_bytes headroom must fail"
        );

        auto c2 = bounded.try_claim_prepin(20 * MIB, 32 * MIB);
        require(static_cast<bool>(c2), "30 MiB + 20 MiB + 32 MiB extra within 100 MiB must succeed");

        {
            auto rsv = bounded.budget().reserve_compute(25 * MIB);
            require(
                !bounded.try_claim_prepin(10 * MIB, 20 * MIB),
                "Prepin claim must respect live MemoryBudget::reserved_bytes"
            );
        }

        storage::ScopedPrepinClaim moved(std::move(c1));
        require(!c1 && static_cast<bool>(moved), "Move-constructed ScopedPrepinClaim must transfer ownership");
        moved = std::move(c2);
        require(!c2 && static_cast<bool>(moved), "Move-assigned ScopedPrepinClaim must release previous claim");
        moved.release();
        require(!moved && moved.bytes() == 0, "Released ScopedPrepinClaim must reset state");

        auto c3 = bounded.try_claim_prepin(35 * MIB, 64 * MIB);
        require(static_cast<bool>(c3), "Prepin budget leaked bytes across move/release lifecycle");

        storage::TieredCache unlimited(storage::TieredCacheConfig { 0, cache_claim_dir });
        require(
            static_cast<bool>(unlimited.try_claim_prepin(512ULL << 30, 64 * MIB)),
            "Unlimited pure-in-memory cache must always grant prepin claims"
        );
    }

    // Build a 2-page synthetic SH3 cloud (~18.9 MiB raw > 8 MiB tight budget).
    constexpr size_t COUNT = 80000;
    const auto input_path = prepin_dir / "bundle_scene.ply";
    {
        splat::Splat cloud(COUNT, 3);
        const Eigen::Quaternionf rot =
            Eigen::Quaternionf(Eigen::AngleAxisf(0.4f, Eigen::Vector3f(1, -2, 2).normalized())).normalized();
        for (size_t page = 0; page < cloud.page_count(); ++page) {
            auto chunk = cloud.pin_write_chunk(page, splat::ColAll, true);
            const auto x = chunk.x(), y = chunk.y(), z = chunk.z(), alpha = chunk.alpha();
            const auto sx = chunk.scale_x(), sy = chunk.scale_y(), sz = chunk.scale_z();
            const auto qx = chunk.quat_x(), qy = chunk.quat_y(), qz = chunk.quat_z(), qw = chunk.quat_w();
            const auto r = chunk.red(), g = chunk.green(), b = chunk.blue();
            for (size_t local = 0; local < chunk.count(); ++local) {
                const size_t i = chunk.start_row() + local;
                x[local] = static_cast<float>(static_cast<int32_t>(i % 40) - 20) * 0.09f;
                y[local] = static_cast<float>(static_cast<int32_t>((i / 40) % 40) - 20) * 0.09f;
                z[local] = static_cast<float>(static_cast<int32_t>(i / 1600) - 25) * 0.09f;
                sx[local] = 0.035f;
                sy[local] = 0.030f;
                sz[local] = 0.040f;
                qx[local] = rot.x();
                qy[local] = rot.y();
                qz[local] = rot.z();
                qw[local] = rot.w();
                alpha[local] = 0.7f + 0.05f * static_cast<float>(i % 5);
                r[local] = 0.2f + static_cast<float>(i % 7) * 0.08f;
                g[local] = 0.25f + static_cast<float>((i + 3) % 7) * 0.07f;
                b[local] = 0.3f + static_cast<float>((i + 5) % 7) * 0.06f;
                const auto sh = chunk.sh_row(local);
                for (size_t c = 0; c < sh.size(); ++c) {
                    sh[c] = static_cast<float>(static_cast<int32_t>((i * 7 + c * 5) % 29) - 14) * 0.005f;
                }
            }
        }
        io::write_splat(input_path, cloud, { .enable_morton_sort = false });
    }

    const io::Json levels = io::Json::array(
        { { { "precision", 1.0 }, { "scaleBoost", 1.0 } }, { { "precision", 0.25 }, { "scaleBoost", 1.01 } } }
    );

    const auto count_bundle_gaussians = [](const std::filesystem::path& bundle_dir) -> size_t {
        const auto meta_path = bundle_dir / "lod-meta.json";
        require(
            std::filesystem::is_regular_file(meta_path) && std::filesystem::file_size(meta_path) > 0,
            "Bundle output missing non-empty lod-meta.json"
        );
        const auto meta = io::read_json(meta_path);
        const auto& files = meta.at("files");
        require(files.is_array() && !files.empty(), "Bundle lod-meta.json files array is empty");
        size_t total = 0;
        for (const auto& entry : files) {
            const auto file_path = bundle_dir / entry.get<std::filesystem::path>();
            require(
                std::filesystem::is_regular_file(file_path) && std::filesystem::file_size(file_path) > 0,
                "Bundle chunk output file is missing or empty"
            );
            const auto decoded = io::read_splat(file_path);
            require(!decoded.empty() && decoded.sh_degree == 3, "Decoded bundle chunk is empty or lost SH3");
            total += decoded.size();
        }
        return total;
    };

    // 2. Dual Write (#low ESZ highPrecision=false -> #high ESZ highPrecision=true) under tight "8MB" budget
    // across both CPU and GPU AutoChunkLod backends.
    size_t cpu_total_high = 0;
    for (const char* backend : { "cpu", "gpu" }) {
        const auto out_dual_low = prepin_dir / (std::string("esz-8mb-low-") + backend);
        const auto out_dual_high = prepin_dir / (std::string("esz-8mb-high-") + backend);
        const auto cache_dual = prepin_dir / (std::string("cache-8mb-dual-") + backend);
        std::filesystem::create_directories(cache_dual);
        pipeline::run(
            { { "version", 1 },
                { "memoryLimit", "8MB" },
                { "cacheDir", cache_dual.generic_string() },
                { "tasks",
                    io::Json::array(
                        { { { "id", "read" }, { "type", "Read" },
                              { "config",
                                  { { "inputs", io::Json::array({ input_path.generic_string() }) },
                                      { "output", "source" } } } },
                            { { "id", "chunk-lod" }, { "type", "AutoChunkLod" },
                                { "config",
                                    { { "input", "source" }, { "output", "lod" }, { "type", "esz" },
                                        { "backend", backend }, { "maxChunkCounts", 28000 }, { "levels", levels } } },
                                { "release", io::Json::array({ "source" }) } },
                            { { "id", "low" }, { "type", "Write" },
                                { "config",
                                    { { "input", "lod" }, { "output", out_dual_low.generic_string() },
                                        { "highPrecision", false }, { "enableMortonSort", true } } } },
                            { { "id", "high" }, { "type", "Write" },
                                { "config",
                                    { { "input", "lod" }, { "output", out_dual_high.generic_string() },
                                        { "highPrecision", true }, { "enableMortonSort", true } } } } }
                    ) } }
        );
        require(
            std::filesystem::exists(cache_dual) && std::filesystem::is_empty(cache_dual),
            "8MB dual ESZ Write pipeline left temporary files in cacheDir"
        );
        const size_t total_low = count_bundle_gaussians(out_dual_low);
        const size_t total_high = count_bundle_gaussians(out_dual_high);
        require(
            total_low > COUNT && total_low == total_high,
            "Dual ESZ Write (#low -> #high) under 8MB budget lost chunks or mismatched Gaussian counts"
        );
        require(
            io::read_json(out_dual_low / "lod-meta.json").at("files") ==
                io::read_json(out_dual_high / "lod-meta.json").at("files"),
            "Dual ESZ Write (#low -> #high) produced mismatched lod-meta.json file lists"
        );
        if (std::string_view(backend) == "cpu") {
            cpu_total_high = total_high;
        }
    }

    // 3. Direct L1 prepin when chunks sit on L2 disk (l2_allocated_disk_bytes > 0) and fit in 75% prepin pool
    //    (explicitly exercising "backend": "cpu" AutoChunkLod):
    //    Morton-sorted WriteTask must fault chunks once into L1 with ZERO redundant L2 writes.
    const auto cache_prepin = prepin_dir / "cache-96mb-prepin";
    const auto out_spz = prepin_dir / "spz-96mb";
    std::filesystem::create_directories(cache_prepin);
    {
        constexpr uint64_t BUDGET_96MIB = 96ULL * 1024ULL * 1024ULL;
        auto cache = std::make_shared<storage::TieredCache>(
            storage::TieredCacheConfig { BUDGET_96MIB, cache_prepin }
        );
        storage::ScopedCacheScope scope(cache);
        pipeline::TaskContext context;
        const auto run_step = [&](std::string_view type, const io::Json& config,
                                  const io::Json& release = io::Json::array()) {
            context.begin_task(release);
            pipeline::create_task(type)->exec(config, context);
            context.finish_task();
        };

        run_step(
            "Read",
            { { "inputs", io::Json::array({ input_path.generic_string() }) }, { "output", "source" } }
        );
        run_step(
            "AutoChunkLod",
            { { "input", "source" }, { "output", "lod" }, { "type", "spz" }, { "backend", "cpu" },
                { "maxChunkCounts", 28000 }, { "levels", levels } },
            io::Json::array({ "source" })
        );

        // Spill all unpinned bundle chunks to L2 disk before WriteTask so l2_allocated_disk_bytes > 0.
        cache->evict_bytes(std::numeric_limits<uint64_t>::max());
        const auto before_write = cache->stats();
        require(
            before_write.l2_allocated_disk_bytes > 0 && before_write.l1_resident_bytes == 0,
            "Pre-write eviction did not spill AutoChunkLod chunks to L2 disk"
        );

        run_step(
            "Write",
            { { "input", "lod" }, { "output", out_spz.generic_string() }, { "version", 3 },
                { "compressLevel", 1 }, { "enableMortonSort", true } }
        );

        const auto after_write = cache->stats();
        require(
            after_write.page_fault_reads > before_write.page_fault_reads,
            "WriteTask did not fault spilled bundle chunks from L2 into L1"
        );
        require(
            after_write.l2_bytes_written == before_write.l2_bytes_written,
            "WriteTask performed redundant L2 swap writes for chunks that fit in 75% L1 prepin pool"
        );
        require(
            count_bundle_gaussians(out_spz) == cpu_total_high,
            "96MB L1-prepinned SPZ bundle Gaussian count differed from 8MB CPU reference"
        );

        // Releasing the final resource must drop both L1 and L2 allocated bytes cleanly to zero.
        context.begin_task(io::Json::array({ "lod" }));
        context.finish_task();
        const auto after_release = cache->stats();
        require(
            after_release.l1_resident_bytes == 0 && after_release.l2_allocated_disk_bytes == 0,
            "Releasing bundle resource left residual L1 or L2 bytes allocated"
        );
    }
    require(
        std::filesystem::exists(cache_prepin) && std::filesystem::is_empty(cache_prepin),
        "96MB L1 prepin test left temporary files in cacheDir"
    );
}

void pipeline_backend_override_precedence(const std::filesystem::path& directory) {
    struct ScopedCoutCapture {
        std::ostringstream buffer;
        std::streambuf* previous;
        ScopedCoutCapture() : previous(std::cout.rdbuf(this->buffer.rdbuf())) {}
        ~ScopedCoutCapture() { std::cout.rdbuf(this->previous); }
        std::string str() const { return this->buffer.str(); }
    };

    const auto backend_dir = directory / "backend-precedence";
    std::filesystem::create_directories(backend_dir);

    // 1. TaskContext::default_backend inheritance and task-level override in requires_gpu + invalid backend rejection.
    {
        const pipeline::TaskContext gpu_ctx(pipeline::PathResolver(), ComputeBackend::Gpu);
        const pipeline::TaskContext cpu_ctx(pipeline::PathResolver(), ComputeBackend::Cpu);
        const auto auto_lod = pipeline::create_task("AutoLod");
        const auto chunk_lod = pipeline::create_task("AutoChunkLod");

        const io::Json auto_inherit { { "input", "src" }, { "output", "out" } };
        const io::Json auto_cpu { { "input", "src" }, { "output", "out" }, { "backend", "cpu" } };
        const io::Json auto_gpu { { "input", "src" }, { "output", "out" }, { "backend", "gpu" } };
        require(auto_lod->requires_gpu(auto_inherit, gpu_ctx), "AutoLod failed to inherit default Gpu backend");
        require(!auto_lod->requires_gpu(auto_inherit, cpu_ctx), "AutoLod failed to inherit default Cpu backend");
        require(!auto_lod->requires_gpu(auto_cpu, gpu_ctx), "AutoLod task backend=cpu failed to override default Gpu");
        require(auto_lod->requires_gpu(auto_gpu, cpu_ctx), "AutoLod task backend=gpu failed to override default Cpu");

        const io::Json chunk_inherit { { "input", "src" }, { "output", "out" }, { "type", "ply" } };
        const io::Json chunk_cpu { { "input", "src" }, { "output", "out" }, { "type", "ply" }, { "backend", "cpu" } };
        const io::Json chunk_gpu { { "input", "src" }, { "output", "out" }, { "type", "ply" }, { "backend", "gpu" } };
        require(chunk_lod->requires_gpu(chunk_inherit, gpu_ctx), "AutoChunkLod failed to inherit default Gpu backend");
        require(!chunk_lod->requires_gpu(chunk_inherit, cpu_ctx), "AutoChunkLod failed to inherit default Cpu backend");
        require(
            !chunk_lod->requires_gpu(chunk_cpu, gpu_ctx),
            "AutoChunkLod task backend=cpu failed to override default Gpu"
        );
        require(
            chunk_lod->requires_gpu(chunk_gpu, cpu_ctx),
            "AutoChunkLod task backend=gpu failed to override default Cpu"
        );

        for (const auto& bad_task_backend : { io::Json("bogus"), io::Json(123) }) {
            bool rejected_auto = false;
            try {
                (void)auto_lod->requires_gpu(
                    { { "input", "src" }, { "output", "out" }, { "backend", bad_task_backend } }, cpu_ctx
                );
            } catch (const std::exception& error) {
                rejected_auto = std::string_view(error.what()).find("LOD backend must be cpu or gpu") !=
                                std::string_view::npos;
            }
            require(rejected_auto, "AutoLod failed to reject invalid task-level backend");

            bool rejected_chunk = false;
            try {
                (void)chunk_lod->requires_gpu(
                    { { "input", "src" }, { "output", "out" }, { "type", "ply" }, { "backend", bad_task_backend } },
                    cpu_ctx
                );
            } catch (const std::exception& error) {
                rejected_chunk = std::string_view(error.what()).find("LOD backend must be cpu or gpu") !=
                                 std::string_view::npos;
            }
            require(rejected_chunk, "AutoChunkLod failed to reject invalid task-level backend");
        }
    }

    // 2. Invalid top-level pipeline "backend" values must be rejected cleanly before running tasks.
    for (const auto& bad_top_backend : { io::Json("bogus"), io::Json(""), io::Json(42), io::Json(true) }) {
        bool rejected = false;
        try {
            pipeline::run({ { "version", 1 }, { "backend", bad_top_backend }, { "tasks", io::Json::array() } });
        } catch (const std::exception& error) {
            rejected =
                std::string_view(error.what()).find("Pipeline backend must be cpu or gpu") != std::string_view::npos;
        }
        require(rejected, "pipeline::run failed to reject invalid top-level backend");
    }

    // 3. End-to-end pipeline::run top-level vs task-level backend inheritance and override precedence
    //    across both AutoLod and AutoChunkLod (> 2,000 rows so actual LOD reduction executes).
    const auto input_path = backend_dir / "input.ply";
    {
        splat::Splat cloud(2400, 0);
        for (size_t i = 0; i < cloud.size(); ++i) {
            cloud.set_mean(
                i,
                { static_cast<float>(i % 16) * 0.08f, static_cast<float>((i / 16) % 15) * 0.08f,
                    static_cast<float>(i / 240) * 0.08f }
            );
            cloud.set_scale(i, { 0.04f, 0.04f, 0.04f });
            cloud.set_opacity(i, 0.8f);
            cloud.set_attribute(i, splat::Red, 0.2f + static_cast<float>(i % 5) * 0.1f);
            cloud.set_attribute(i, splat::Green, 0.3f + static_cast<float>((i + 1) % 5) * 0.1f);
            cloud.set_attribute(i, splat::Blue, 0.4f + static_cast<float>((i + 2) % 5) * 0.1f);
        }
        io::write_splat(input_path, cloud, { .enable_morton_sort = false });
    }

    const io::Json levels = io::Json::array(
        { { { "precision", 1.0 }, { "scaleBoost", 1.0 } }, { { "precision", 0.5 }, { "scaleBoost", 1.0 } } }
    );
    const auto equal_chunk_bundles = [](const std::filesystem::path& left_dir, const std::filesystem::path& right_dir,
                                         const char* message) {
        const auto left_meta = io::read_json(left_dir / "lod-meta.json");
        const auto right_meta = io::read_json(right_dir / "lod-meta.json");
        require(left_meta == right_meta, message);
        for (const auto& entry : left_meta.at("files")) {
            const auto rel = entry.get<std::filesystem::path>();
            equal_splat_chunks(io::read_splat(left_dir / rel), io::read_splat(right_dir / rel), message);
        }
    };
    const auto run_capturing_cout = [](const io::Json& spec) {
        ScopedCoutCapture capture;
        pipeline::run(spec);
        return capture.str();
    };

    // Pure top-level "cpu" reference (no task-level backend): must NOT initialize [Task:GPU].
    const auto cpu_ref_auto = backend_dir / "cpu_ref_auto.ply";
    const auto cpu_ref_chunk = backend_dir / "cpu_ref_chunk";
    const std::string cpu_ref_log = run_capturing_cout(
        { { "version", 1 },
            { "backend", "cpu" },
            { "tasks",
                io::Json::array(
                    { { { "id", "read" }, { "type", "Read" },
                          { "config",
                              { { "inputs", io::Json::array({ input_path.generic_string() }) },
                                  { "output", "src" } } } },
                        { { "id", "auto" }, { "type", "AutoLod" },
                            { "config", { { "input", "src" }, { "output", "auto_out" }, { "ratio", 0.5 } } } },
                        { { "id", "write-auto" }, { "type", "Write" },
                            { "config",
                                { { "input", "auto_out" }, { "output", cpu_ref_auto.generic_string() },
                                    { "enableMortonSort", false } } } },
                        { { "id", "chunk" }, { "type", "AutoChunkLod" },
                            { "config",
                                { { "input", "src" }, { "output", "chunk_out" }, { "type", "ply" },
                                    { "maxChunkCounts", 2400 }, { "levels", levels } } } },
                        { { "id", "write-chunk" }, { "type", "Write" },
                            { "config",
                                { { "input", "chunk_out" }, { "output", cpu_ref_chunk.generic_string() },
                                    { "enableMortonSort", false } } } } }
                ) } }
    );
    require(
        cpu_ref_log.find("[Task:GPU]") == std::string::npos,
        "Top-level backend=cpu unexpectedly initialized GPU adapter"
    );

    // Pure top-level "gpu" reference (no task-level backend): MUST initialize [Task:GPU].
    const auto gpu_ref_auto = backend_dir / "gpu_ref_auto.ply";
    const auto gpu_ref_chunk = backend_dir / "gpu_ref_chunk";
    const std::string gpu_ref_log = run_capturing_cout(
        { { "version", 1 },
            { "backend", "gpu" },
            { "tasks",
                io::Json::array(
                    { { { "id", "read" }, { "type", "Read" },
                          { "config",
                              { { "inputs", io::Json::array({ input_path.generic_string() }) },
                                  { "output", "src" } } } },
                        { { "id", "auto" }, { "type", "AutoLod" },
                            { "config", { { "input", "src" }, { "output", "auto_out" }, { "ratio", 0.5 } } } },
                        { { "id", "write-auto" }, { "type", "Write" },
                            { "config",
                                { { "input", "auto_out" }, { "output", gpu_ref_auto.generic_string() },
                                    { "enableMortonSort", false } } } },
                        { { "id", "chunk" }, { "type", "AutoChunkLod" },
                            { "config",
                                { { "input", "src" }, { "output", "chunk_out" }, { "type", "ply" },
                                    { "maxChunkCounts", 2400 }, { "levels", levels } } } },
                        { { "id", "write-chunk" }, { "type", "Write" },
                            { "config",
                                { { "input", "chunk_out" }, { "output", gpu_ref_chunk.generic_string() },
                                    { "enableMortonSort", false } } } } }
                ) } }
    );
    require(
        gpu_ref_log.find("[Task:GPU]") != std::string::npos,
        "Top-level backend=gpu did not initialize GPU adapter for LOD tasks"
    );

    // Direction A: Top-level "backend": "cpu" inherited by AutoLod/AutoChunkLod, overridden by task "backend": "gpu".
    const auto top_cpu_inh_auto = backend_dir / "top_cpu_inh_auto.ply";
    const auto top_cpu_inh_chunk = backend_dir / "top_cpu_inh_chunk";
    const auto top_cpu_ovr_auto = backend_dir / "top_cpu_ovr_auto.ply";
    const auto top_cpu_ovr_chunk = backend_dir / "top_cpu_ovr_chunk";
    const std::string top_cpu_mix_log = run_capturing_cout(
        { { "version", 1 },
            { "backend", "cpu" },
            { "tasks",
                io::Json::array(
                    { { { "id", "read" }, { "type", "Read" },
                          { "config",
                              { { "inputs", io::Json::array({ input_path.generic_string() }) },
                                  { "output", "src" } } } },
                        { { "id", "inh-auto" }, { "type", "AutoLod" },
                            { "config", { { "input", "src" }, { "output", "inh_auto" }, { "ratio", 0.5 } } } },
                        { { "id", "w-inh-auto" }, { "type", "Write" },
                            { "config",
                                { { "input", "inh_auto" }, { "output", top_cpu_inh_auto.generic_string() },
                                    { "enableMortonSort", false } } } },
                        { { "id", "inh-chunk" }, { "type", "AutoChunkLod" },
                            { "config",
                                { { "input", "src" }, { "output", "inh_chunk" }, { "type", "ply" },
                                    { "maxChunkCounts", 2400 }, { "levels", levels } } } },
                        { { "id", "w-inh-chunk" }, { "type", "Write" },
                            { "config",
                                { { "input", "inh_chunk" }, { "output", top_cpu_inh_chunk.generic_string() },
                                    { "enableMortonSort", false } } } },
                        { { "id", "ovr-auto" }, { "type", "AutoLod" },
                            { "config",
                                { { "input", "src" }, { "output", "ovr_auto" }, { "ratio", 0.5 },
                                    { "backend", "gpu" } } } },
                        { { "id", "w-ovr-auto" }, { "type", "Write" },
                            { "config",
                                { { "input", "ovr_auto" }, { "output", top_cpu_ovr_auto.generic_string() },
                                    { "enableMortonSort", false } } } },
                        { { "id", "ovr-chunk" }, { "type", "AutoChunkLod" },
                            { "config",
                                { { "input", "src" }, { "output", "ovr_chunk" }, { "type", "ply" },
                                    { "backend", "gpu" }, { "maxChunkCounts", 2400 }, { "levels", levels } } } },
                        { { "id", "w-ovr-chunk" }, { "type", "Write" },
                            { "config",
                                { { "input", "ovr_chunk" }, { "output", top_cpu_ovr_chunk.generic_string() },
                                    { "enableMortonSort", false } } } } }
                ) } }
    );
    const auto inh_chunk_pos = top_cpu_mix_log.find("[Task:AutoChunkLod#inh-chunk]");
    const auto gpu_banner_pos = top_cpu_mix_log.find("[Task:GPU]");
    const auto ovr_auto_pos = top_cpu_mix_log.find("[Task:AutoLod#ovr-auto]");
    require(
        inh_chunk_pos != std::string::npos && gpu_banner_pos != std::string::npos &&
            ovr_auto_pos != std::string::npos && inh_chunk_pos < gpu_banner_pos && gpu_banner_pos < ovr_auto_pos,
        "GPU initialization occurred on inherited CPU tasks instead of first task-level backend=gpu override"
    );
    equal_splat_chunks(
        io::read_splat(top_cpu_inh_auto), io::read_splat(cpu_ref_auto),
        "AutoLod inheriting top-level backend=cpu differed from pure CPU reference"
    );
    equal_chunk_bundles(
        top_cpu_inh_chunk, cpu_ref_chunk,
        "AutoChunkLod inheriting top-level backend=cpu differed from pure CPU reference"
    );
    equal_splat_chunks(
        io::read_splat(top_cpu_ovr_auto), io::read_splat(gpu_ref_auto),
        "AutoLod overriding top-level backend=cpu with task backend=gpu differed from pure GPU reference"
    );
    equal_chunk_bundles(
        top_cpu_ovr_chunk, gpu_ref_chunk,
        "AutoChunkLod overriding top-level backend=cpu with task backend=gpu differed from pure GPU reference"
    );

    // Direction B1: Top-level "backend": "gpu" where all LOD tasks override with task "backend": "cpu"
    // must NOT initialize [Task:GPU].
    const auto top_gpu_all_cpu_auto = backend_dir / "top_gpu_all_cpu_auto.ply";
    const auto top_gpu_all_cpu_chunk = backend_dir / "top_gpu_all_cpu_chunk";
    const std::string top_gpu_all_cpu_log = run_capturing_cout(
        { { "version", 1 },
            { "backend", "gpu" },
            { "tasks",
                io::Json::array(
                    { { { "id", "read" }, { "type", "Read" },
                          { "config",
                              { { "inputs", io::Json::array({ input_path.generic_string() }) },
                                  { "output", "src" } } } },
                        { { "id", "ovr-auto" }, { "type", "AutoLod" },
                            { "config",
                                { { "input", "src" }, { "output", "ovr_auto" }, { "ratio", 0.5 },
                                    { "backend", "cpu" } } } },
                        { { "id", "w-ovr-auto" }, { "type", "Write" },
                            { "config",
                                { { "input", "ovr_auto" }, { "output", top_gpu_all_cpu_auto.generic_string() },
                                    { "enableMortonSort", false } } } },
                        { { "id", "ovr-chunk" }, { "type", "AutoChunkLod" },
                            { "config",
                                { { "input", "src" }, { "output", "ovr_chunk" }, { "type", "ply" },
                                    { "backend", "cpu" }, { "maxChunkCounts", 2400 }, { "levels", levels } } } },
                        { { "id", "w-ovr-chunk" }, { "type", "Write" },
                            { "config",
                                { { "input", "ovr_chunk" }, { "output", top_gpu_all_cpu_chunk.generic_string() },
                                    { "enableMortonSort", false } } } } }
                ) } }
    );
    require(
        top_gpu_all_cpu_log.find("[Task:GPU]") == std::string::npos,
        "Task-level backend=cpu overrides failed to suppress GPU initialization under top-level backend=gpu"
    );
    equal_splat_chunks(
        io::read_splat(top_gpu_all_cpu_auto), io::read_splat(cpu_ref_auto),
        "AutoLod overriding top-level backend=gpu with task backend=cpu differed from pure CPU reference"
    );
    equal_chunk_bundles(
        top_gpu_all_cpu_chunk, cpu_ref_chunk,
        "AutoChunkLod overriding top-level backend=gpu with task backend=cpu differed from pure CPU reference"
    );

    // Direction B2: Top-level "backend": "gpu" inherited by AutoLod/AutoChunkLod alongside task "backend": "cpu".
    const auto top_gpu_inh_auto = backend_dir / "top_gpu_inh_auto.ply";
    const auto top_gpu_inh_chunk = backend_dir / "top_gpu_inh_chunk";
    const auto top_gpu_ovr_auto = backend_dir / "top_gpu_ovr_auto.ply";
    const auto top_gpu_ovr_chunk = backend_dir / "top_gpu_ovr_chunk";
    const std::string top_gpu_mix_log = run_capturing_cout(
        { { "version", 1 },
            { "backend", "gpu" },
            { "tasks",
                io::Json::array(
                    { { { "id", "read" }, { "type", "Read" },
                          { "config",
                              { { "inputs", io::Json::array({ input_path.generic_string() }) },
                                  { "output", "src" } } } },
                        { { "id", "ovr-auto" }, { "type", "AutoLod" },
                            { "config",
                                { { "input", "src" }, { "output", "ovr_auto" }, { "ratio", 0.5 },
                                    { "backend", "cpu" } } } },
                        { { "id", "w-ovr-auto" }, { "type", "Write" },
                            { "config",
                                { { "input", "ovr_auto" }, { "output", top_gpu_ovr_auto.generic_string() },
                                    { "enableMortonSort", false } } } },
                        { { "id", "ovr-chunk" }, { "type", "AutoChunkLod" },
                            { "config",
                                { { "input", "src" }, { "output", "ovr_chunk" }, { "type", "ply" },
                                    { "backend", "cpu" }, { "maxChunkCounts", 2400 }, { "levels", levels } } } },
                        { { "id", "w-ovr-chunk" }, { "type", "Write" },
                            { "config",
                                { { "input", "ovr_chunk" }, { "output", top_gpu_ovr_chunk.generic_string() },
                                    { "enableMortonSort", false } } } },
                        { { "id", "inh-auto" }, { "type", "AutoLod" },
                            { "config", { { "input", "src" }, { "output", "inh_auto" }, { "ratio", 0.5 } } } },
                        { { "id", "w-inh-auto" }, { "type", "Write" },
                            { "config",
                                { { "input", "inh_auto" }, { "output", top_gpu_inh_auto.generic_string() },
                                    { "enableMortonSort", false } } } },
                        { { "id", "inh-chunk" }, { "type", "AutoChunkLod" },
                            { "config",
                                { { "input", "src" }, { "output", "inh_chunk" }, { "type", "ply" },
                                    { "maxChunkCounts", 2400 }, { "levels", levels } } } },
                        { { "id", "w-inh-chunk" }, { "type", "Write" },
                            { "config",
                                { { "input", "inh_chunk" }, { "output", top_gpu_inh_chunk.generic_string() },
                                    { "enableMortonSort", false } } } } }
                ) } }
    );
    const auto ovr_chunk_b2_pos = top_gpu_mix_log.find("[Task:AutoChunkLod#ovr-chunk]");
    const auto gpu_b2_pos = top_gpu_mix_log.find("[Task:GPU]");
    const auto inh_auto_b2_pos = top_gpu_mix_log.find("[Task:AutoLod#inh-auto]");
    require(
        ovr_chunk_b2_pos != std::string::npos && gpu_b2_pos != std::string::npos &&
            inh_auto_b2_pos != std::string::npos && ovr_chunk_b2_pos < gpu_b2_pos && gpu_b2_pos < inh_auto_b2_pos,
        "GPU initialization occurred on task-level backend=cpu override instead of first inherited backend=gpu task"
    );
    equal_splat_chunks(
        io::read_splat(top_gpu_ovr_auto), io::read_splat(cpu_ref_auto),
        "AutoLod task backend=cpu override differed from pure CPU reference"
    );
    equal_chunk_bundles(
        top_gpu_ovr_chunk, cpu_ref_chunk,
        "AutoChunkLod task backend=cpu override differed from pure CPU reference"
    );
    equal_splat_chunks(
        io::read_splat(top_gpu_inh_auto), io::read_splat(gpu_ref_auto),
        "AutoLod inheriting top-level backend=gpu differed from pure GPU reference"
    );
    equal_chunk_bundles(
        top_gpu_inh_chunk, gpu_ref_chunk,
        "AutoChunkLod inheriting top-level backend=gpu differed from pure GPU reference"
    );

    // If a secondary UMA adapter (e.g. D3D12 WARP on a discrete-GPU host) is enumerated, verify top-level + override
    // execution directly on that UMA device as well.
    const auto devices = gpu::enumerate_devices();
    if (!devices.empty() && !devices[0].unified_memory) {
        for (const auto& dev : devices) {
            if (dev.unified_memory) {
                const auto uma_auto = backend_dir / "uma_auto.ply";
                const auto uma_chunk = backend_dir / "uma_chunk";
                const std::string uma_log = run_capturing_cout(
                    { { "version", 1 },
                        { "gpu", dev.index },
                        { "backend", "cpu" },
                        { "memoryLimit", "512KB" },
                        { "tasks",
                            io::Json::array(
                                { { { "id", "read" }, { "type", "Read" },
                                      { "config",
                                          { { "inputs", io::Json::array({ input_path.generic_string() }) },
                                              { "output", "src" } } } },
                                    { { "id", "ovr-auto" }, { "type", "AutoLod" },
                                        { "config",
                                            { { "input", "src" }, { "output", "ovr_auto" }, { "ratio", 0.5 },
                                                { "backend", "gpu" } } } },
                                    { { "id", "w-auto" }, { "type", "Write" },
                                        { "config",
                                            { { "input", "ovr_auto" }, { "output", uma_auto.generic_string() },
                                                { "enableMortonSort", false } } } },
                                    { { "id", "ovr-chunk" }, { "type", "AutoChunkLod" },
                                        { "config",
                                            { { "input", "src" }, { "output", "ovr_chunk" }, { "type", "ply" },
                                                { "backend", "gpu" }, { "maxChunkCounts", 2400 },
                                                { "levels", levels } } } },
                                    { { "id", "w-chunk" }, { "type", "Write" },
                                        { "config",
                                            { { "input", "ovr_chunk" }, { "output", uma_chunk.generic_string() },
                                                { "enableMortonSort", false } } } } }
                            ) } }
                );
                require(
                    uma_log.find("[Task:GPU]") != std::string::npos,
                    "UMA device override run did not initialize GPU adapter"
                );
                const auto uma_decoded = io::read_splat(uma_auto);
                require(
                    uma_decoded.size() > 0 && uma_decoded.size() <= 1200,
                    "UMA AutoLod override failed to reduce 2,400-point cloud"
                );
                require(
                    io::read_json(uma_chunk / "lod-meta.json").at("levels").get<size_t>() == 2,
                    "UMA AutoChunkLod override emitted invalid metadata"
                );
                break;
            }
        }
    }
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
                points.set_attribute(i, a, static_cast<float>(std::sin((i + 1) * (a + 1))));
                points.set_attribute(i, splat::ScaleX + a, 0.125f);
                points.set_attribute(i, splat::Red + a, static_cast<float>((i + a) % 8) / 8);
            }
            points.set_attribute(i, splat::Alpha, 0.75f);
            points.set_attribute(i, splat::QuatW, 1);
            for (size_t c = 0; c < points.sh_count(); ++c) {
                points.set_attribute(i, splat::ShOffset + c, static_cast<float>(std::sin(i + c) * 0.1));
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
                        std::abs(decoded.attribute(i, a) - points.attribute(i, a)) < 0.001,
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
            require(high.mean(i).x() == points.mean(i).x(), "High precision ESZ positions changed");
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
                    rotations.set_attribute(i, splat::ScaleX + a, 1);
                }
                rotations.set_attribute(i, splat::Alpha, 0.5f);
                for (size_t c = 0; c < 4; ++c) {
                    rotations.set_attribute(i, splat::QuatX + c, i == 2 ? 0 : quaternion[c] * (i == 0 ? 1 : -1));
                }
            }
            io::write_splat(directory / "rotations.ply", rotations, { .enable_morton_sort = false });
            const auto normalized = io::read_splat(directory / "rotations.ply");
            require(
                normalized.rotation(0).w() < 0 && normalized.rotation(1).w() > 0,
                "Input normalization changed quaternion signs"
            );
            require(
                std::abs(normalized.rotation(0).norm() - 1) < 1e-6f,
                "Input normalization did not produce a unit quaternion"
            );
            require(
                normalized.rotation(0).angularDistance(normalized.rotation(1)) < 1e-6f,
                "Equivalent quaternion signs changed rotation"
            );
            for (size_t c = splat::QuatX; c <= splat::QuatW; ++c) {
                require(
                    normalized.attribute(0, c) == -normalized.attribute(1, c),
                    "Input normalization changed quaternion component signs"
                );
                require(
                    normalized.attribute(2, c) == 0, "Zero quaternion changed during input normalization"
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
        const auto empty_schedule =
            spatial::cluster_schedule(0, 129, 48, { 128 * 1024 * 1024, 65535, 32 * 1024 * 1024 });
        require(
            empty_schedule.batch_rows == 0 && empty_schedule.cached_batches == 0 && empty_schedule.streaming_slots == 0,
            "Empty cluster schedule must return zeros"
        );
        // Explicit release of the output key on an in-place (input == output) task must not destroy the output.
        {
            pipeline::TaskContext inplace_ctx;
            inplace_ctx.set({ { "output", "a" } }, std::make_shared<splat::Splat>(points));
            inplace_ctx.begin_task(io::Json::array({ "a" }));
            pipeline::create_task("Select")->exec(
                { { "input", "a" }, { "output", "a" }, { "indices", io::Json::array({ 0, 1, 2, 3 }) } }, inplace_ctx
            );
            inplace_ctx.finish_task();
            require(
                inplace_ctx.splat_ptr({ { "input", "a" } })->size() == 4,
                "In-place release erased the newly written output slot"
            );
            pipeline::run(
                { { "version", 1 },
                    { "tasks",
                        io::Json::array(
                            { { { "id", "read" }, { "type", "Read" },
                                  { "config",
                                      { { "inputs", io::Json::array({ path("input.ply") }) }, { "output", "a" } } } },
                                { { "id", "select" }, { "type", "Select" },
                                    { "config",
                                        { { "input", "a" }, { "output", "a" },
                                            { "indices", io::Json::array({ 0, 1, 2 }) } } },
                                    { "release", io::Json::array({ "a" }) } },
                                { { "id", "write" }, { "type", "Write" },
                                    { "config",
                                        { { "input", "a" }, { "output", path("inplace.ply") },
                                            { "enableMortonSort", false } } } } }
                        ) } }
            );
            require(
                io::read_splat(directory / "inplace.ply").size() == 3,
                "Pipeline in-place release erased output before downstream Write"
            );
        }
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
        out_of_core_low_memory_pipeline(directory);
        auto_lod_adaptive_paths(directory);
        chunk_bundle_write_l1_prepin(directory);
        pipeline_backend_override_precedence(directory);
        std::cout << "Pipeline, formats, short scores, and voxel topology contracts passed\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
