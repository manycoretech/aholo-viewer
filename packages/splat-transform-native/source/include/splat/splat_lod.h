#pragma once
#include <gpu/context.h>
#include <splat/splat.h>
#include <splat/splat_block.h>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace splat_transform::splat::lod {
using BackendType = ComputeBackend;
using splat_transform::requires_gpu;

struct SplatLevelParameters {
    float precision;
    float scale_boost;
};

struct Block {
    Eigen::AlignedBox3f bounds;
    std::vector<uint32_t> references;
};

struct BlockedSplat {
    std::vector<Splat> splats;
    std::vector<Block> blocks;
};

BlockedSplat generate_blocked_lod(
    Splat input,
    std::span<const SplatLevelParameters> parameters,
    float precision,
    block::SplitNormal normal,
    bool retain_base_level = true,
    BackendType backend = BackendType::Gpu
);
Splat generate_single_lod(
    Splat input,
    size_t target_count,
    block::SplitNormal normal = block::SplitNormal::None,
    BackendType backend = BackendType::Gpu
);
} // namespace splat_transform::splat::lod
