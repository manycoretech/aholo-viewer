#include <pipeline/tasks/split.h>
#include "pipeline/lod_support.h"
#include <splat/splat_block.h>
#include <utility/logger.h>
#include <storage/tiered_cache.h>
#include <algorithm>
#include <stdexcept>

namespace splat_transform::pipeline {
using io::Json;
void SplitTask::exec(const Json& config, TaskContext& context) const {
    const auto max_count = max_chunk_count(config);
    const auto normal = split_normal(config);
    const auto ext = config.at("type").get<std::string>();
    auto data = context.take_splat(config);
    const auto count = data.size();
    auto& logger = utility::logger();
    logger.info("loaded -> \"", config.at("input").get<std::string>(), '"');
    logger.info("block precision -> ", max_count);
    logger.info("splitting splat");
    auto elapsed = logger.time("split elapsed");
    const float precision = count ? std::min(1.0f, static_cast<float>(max_count) / static_cast<float>(count)) : 1.0f;
    if (!(precision > 0.0f && precision <= 1.0f)) {
        throw std::runtime_error("Invalid LOD configuration");
    }
    if (!data.empty() && precision < 1.0f) {
        data.compute_bounding_box();
    }
    auto splats = splat::block::split(std::move(data), precision, normal, false);
    elapsed.finish();
    std::vector<SingleFile> files;
    files.reserve(splats.size());
    for (size_t i = 0; i < splats.size(); ++i) {
        auto chunk = std::make_shared<splat::Splat>(std::move(splats[i]));
        chunk->demote_to_archive();
        storage::TieredCache::evict_current_if_over_budget();
        files.push_back({ "block_" + std::to_string(i) + "." + ext, std::move(chunk) });
    }
    context.set(config, std::move(files));
}
} // namespace splat_transform::pipeline
