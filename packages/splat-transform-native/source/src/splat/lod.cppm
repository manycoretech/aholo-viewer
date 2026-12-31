export module splat_transform.splat.lod;

import std;
import splat_transform.third_party.eigen;
import splat_transform.utility;
import splat_transform.storage;
import splat_transform.gpu.backend;
import splat_transform.splat.data;
import splat_transform.splat.ops;
import splat_transform.splat.block;
import splat_transform.splat.lod_cpu;
import splat_transform.splat.lod_gpu;

namespace splat_transform::splat::lod {

export using BackendType = ComputeBackend;
export using splat_transform::requires_gpu;

export struct SplatLevelParameters {
    float precision;
    float scale_boost;
};

export struct Block {
    Eigen::AlignedBox3f bounds;
    std::vector<uint32_t> references;
};

export struct BlockedSplat {
    std::vector<Splat> splats;
    std::vector<Block> blocks;
};

inline constexpr size_t AUTO_LOD_MIN_BLOCK_ROWS = 250000;
inline constexpr size_t AUTO_LOD_MAX_BLOCK_ROWS = 3000000;
inline constexpr size_t MIN_REDUCE_SIZE = 2000;

void warn_if_lod_block_exceeds_budget(
    const std::shared_ptr<storage::TieredCache>& cache, size_t block_rows, size_t attr_count, bool retain_base_level
) {
    if (!cache || cache->budget().is_unlimited()) {
        return;
    }
    const uint64_t block_bytes = estimate_lod_warning_bytes(block_rows, attr_count);
    const uint64_t limit = cache->budget().limit_bytes();
    if (block_bytes <= limit) {
        return;
    }
    utility::logger().warn(
        "Largest LOD block (", block_rows, " Gaussians, estimated working set ",
        utility::format_size(static_cast<size_t>(block_bytes)), ") exceeds memoryLimit (",
        utility::format_size(static_cast<size_t>(limit)),
        "); processing one block at a time may temporarily exceed memoryLimit.",
        retain_base_level ? " Increase memoryLimit or reduce maxChunkCounts." : " Increase memoryLimit."
    );
}

struct BlockLodResult {
    Eigen::AlignedBox3f bounds;
    std::vector<Splat> splats;
    std::vector<uint32_t> levels;
};

template<typename LodSession>
BlockLodResult generate_block_lod(
    size_t id,
    Splat src_block,
    std::span<const SplatLevelParameters> parameters,
    bool retain_base_level,
    LodSession& session
) {
    BlockLodResult result;
    result.bounds = src_block.bounding_box;
    src_block.restore_default_tiers();
    const size_t base_count = src_block.size();
    result.splats.push_back(std::move(src_block));
    result.levels.push_back(0);
    bool has_working = false;
    std::shared_ptr<storage::TieredCache> cache;

    auto init_working = [&](Splat& current) {
        cache = current.table().cache() ? current.table().cache() : storage::TieredCache::current();
        session.load_pruned_splat(current, /*sanitize_scales=*/false);
        has_working = true;
        if (!retain_base_level) {
            current.clear();
        } else {
            current.demote_to_archive();
        }
        if constexpr (requires { session.notify_size_changed(); }) {
            session.notify_size_changed();
        }
        if (cache) {
            cache->evict_if_over_budget();
        }
    };
    auto push_working_level = [&]() {
        if (session.size() == 0) {
            return;
        }
        Splat reduced = session.to_splat(cache);
        reduced.demote_to_archive();
        result.splats.push_back(std::move(reduced));
        if (cache) {
            cache->evict_if_over_budget();
        }
    };

    for (const auto& parameter : parameters) {
        const auto target_count =
            std::max(static_cast<size_t>(std::floor(static_cast<double>(base_count) * parameter.precision)), 1uz);
        auto& current = result.splats.back();
        if (current.size() > MIN_REDUCE_SIZE && target_count < current.size()) {
            if (!has_working) {
                init_working(current);
            } else {
                current.demote_to_archive();
                if (cache) {
                    cache->evict_if_over_budget();
                }
            }
            if (session.size() > 0) {
                session.reduce_inplace(id, target_count, parameter.scale_boost);
                push_working_level();
            }
        } else if (!has_working && !retain_base_level) {
            // Match unsplit AutoLod opacity-pruning parity even on <= 2000-row split leaves.
            init_working(current);
            push_working_level();
        }
        result.levels.push_back(static_cast<uint32_t>(result.splats.size() - 1));
    }
    for (auto& level_splat : result.splats) {
        level_splat.demote_to_archive();
    }
    return result;
}

export BlockedSplat generate_blocked_lod(
    Splat input,
    std::span<const SplatLevelParameters> parameters,
    float precision,
    block::SplitNormal normal,
    bool retain_base_level = true,
    BackendType backend = BackendType::Gpu
) {
    if (!(precision > 0 && precision <= 1) || parameters.empty()) {
        throw std::runtime_error("Invalid LOD configuration");
    }
    BlockedSplat output;
    if (input.empty()) {
        output.splats.push_back(std::move(input));
        output.blocks.push_back(
            { Eigen::AlignedBox3f(Eigen::Vector3f::Zero(), Eigen::Vector3f::Zero()),
                std::vector<uint32_t>(parameters.size(), 0) }
        );
        return output;
    }
    const auto cache = input.table().cache() ? input.table().cache() : storage::TieredCache::current();
    input.prepare_lod();
    auto blocks = block::split(std::move(input), precision, normal);
    const auto lod_parameters = parameters.subspan(1);
    if (lod_parameters.empty()) {
        output.splats.reserve(blocks.size());
        output.blocks.reserve(blocks.size());
        for (size_t index = 0; index < blocks.size(); ++index) {
            Block block { blocks[index].bounding_box, { static_cast<uint32_t>(output.splats.size()) } };
            blocks[index].demote_to_archive();
            output.splats.push_back(std::move(blocks[index]));
            output.blocks.push_back(std::move(block));
        }
        return output;
    }

    // Longest-Processing-Time-First execution order (descending size, tie-breaking by block index).
    std::vector<size_t> order(blocks.size());
    std::ranges::iota(order, 0uz);
    std::ranges::stable_sort(order, [&](size_t lhs, size_t rhs) { return blocks[lhs].size() > blocks[rhs].size(); });
    std::unique_ptr<GpuLodSession> gpu_session;
    if (!order.empty()) {
        const size_t max_rows = blocks[order[0]].size();
        warn_if_lod_block_exceeds_budget(cache, max_rows, blocks[order[0]].attribute_count(), retain_base_level);
        if (backend == BackendType::Gpu) {
            gpu_session = GpuLodSession::try_create(max_rows, blocks[order[0]].sh_degree, cache);
        }
    }

    std::vector<BlockLodResult> block_results(blocks.size());
    if (gpu_session != nullptr) {
        for (size_t idx : order) {
            block_results[idx] =
                generate_block_lod(idx, std::move(blocks[idx]), lod_parameters, retain_base_level, *gpu_session);
            if (cache) {
                cache->evict_if_over_budget();
            }
        }
        gpu_session.reset();
        if (cache) {
            cache->evict_if_over_budget();
        }
    } else {
        run_cpu_blocked_lod(blocks, order, cache, [&](size_t idx, Splat block, CpuLodCloud& cpu_cloud) {
            block_results[idx] =
                generate_block_lod(idx, std::move(block), lod_parameters, retain_base_level, cpu_cloud);
        });
    }

    output.blocks.reserve(block_results.size());
    for (auto& entry : block_results) {
        Block block;
        block.bounds = entry.bounds;
        const auto base = static_cast<uint32_t>(output.splats.size());
        for (uint32_t ref : entry.levels) {
            block.references.push_back(base + ref);
        }
        output.splats.append_range(entry.splats | std::views::as_rvalue);
        output.blocks.push_back(std::move(block));
    }
    return output;
}

export Splat generate_single_lod(
    Splat input,
    size_t target_count,
    block::SplitNormal normal = block::SplitNormal::None,
    BackendType backend = BackendType::Gpu
) {
    if (input.empty()) {
        return input;
    }
    const size_t input_size = input.size();
    const size_t attr_count = input.attribute_count();
    const auto cache = input.table().cache() ? input.table().cache() : storage::TieredCache::current();
    const bool unlimited = !cache || cache->budget().is_unlimited();

    size_t b_max = AUTO_LOD_MAX_BLOCK_ROWS;
    auto compute_cpu_b_max = [&]() noexcept -> size_t {
        if (unlimited) {
            return AUTO_LOD_MAX_BLOCK_ROWS;
        }
        const uint64_t bytes_per_row = estimate_lod_bytes(1, attr_count);
        const uint64_t limit = cache->budget().limit_bytes();
        const uint64_t usable = (limit / 4) * 3 + ((limit % 4) * 3) / 4;
        return static_cast<size_t>(
            std::clamp<uint64_t>(usable / bytes_per_row, AUTO_LOD_MIN_BLOCK_ROWS, AUTO_LOD_MAX_BLOCK_ROWS)
        );
    };
    if (backend == BackendType::Gpu) {
        if (const auto gpu_max = recommend_gpu_single_lod_max_rows(attr_count, input.sh_degree, cache)) {
            b_max = std::clamp(*gpu_max, AUTO_LOD_MIN_BLOCK_ROWS, AUTO_LOD_MAX_BLOCK_ROWS);
        } else {
            b_max = compute_cpu_b_max();
        }
    } else {
        b_max = compute_cpu_b_max();
    }

    if (input_size <= MIN_REDUCE_SIZE || target_count >= input_size) {
        if (backend == BackendType::Gpu) {
            (void)GpuLodSession::try_create(input_size, input.sh_degree, cache);
        }
        input.prepare_lod();
        input.restore_default_tiers();
        return input;
    }

    if (input_size <= b_max) {
        if (!unlimited) {
            warn_if_lod_block_exceeds_budget(cache, input_size, attr_count, /*retain_base_level=*/false);
        }
        const size_t effective_target = std::max(target_count, 1uz);
        if (backend == BackendType::Gpu) {
            if (auto gpu_session = GpuLodSession::try_create(input_size, input.sh_degree, cache)) {
                const size_t loaded = gpu_session->load_pruned_splat(input, /*sanitize_scales=*/true);
                input.clear();
                if (cache) {
                    cache->evict_if_over_budget();
                }
                if (loaded > MIN_REDUCE_SIZE && effective_target < loaded) {
                    gpu_session->reduce_inplace(0, effective_target, 1.0f);
                }
                Splat result = gpu_session->to_splat(cache);
                gpu_session.reset();
                if (cache) {
                    cache->evict_if_over_budget();
                }
                result.restore_default_tiers();
                return result;
            }
        }
        return run_cpu_single_lod(std::move(input), effective_target, MIN_REDUCE_SIZE, cache);
    }

    const float block_precision = std::clamp(
        static_cast<float>(static_cast<double>(b_max) / static_cast<double>(input_size)), 1e-7f, 1.0f
    );
    const std::array levels {
        SplatLevelParameters { 1.0f, 1.0f },
        SplatLevelParameters { static_cast<float>(static_cast<double>(target_count) / static_cast<double>(input_size)),
            1.0f }
    };
    auto blocked =
        generate_blocked_lod(std::move(input), levels, block_precision, normal, /*retain_base_level=*/false, backend);
    std::vector<Splat> parts;
    parts.reserve(blocked.blocks.size());
    for (const auto& block : blocked.blocks) {
        parts.push_back(std::move(blocked.splats[block.references[1]]));
    }
    Splat result = splat::combine(std::move(parts));
    result.restore_default_tiers();
    return result;
}

} // namespace splat_transform::splat::lod
