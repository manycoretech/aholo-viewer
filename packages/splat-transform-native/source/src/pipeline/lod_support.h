#pragma once
#include <pipeline/context.h>
#include <splat/splat_block.h>
#include <splat/splat_lod.h>

namespace splat_transform::pipeline {
float number(const io::Json& config, const char* key, float fallback);
size_t max_chunk_count(const io::Json& config);
splat::block::SplitNormal split_normal(const io::Json& config);
splat::lod::BackendType lod_backend(
    const io::Json& config, ComputeBackend default_backend = ComputeBackend::Gpu
);
size_t target_count(const splat::Splat& splat, const io::Json& config, float ratio, float count);
} // namespace splat_transform::pipeline
