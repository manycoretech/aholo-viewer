#include <pipeline/tasks/split.h>
#include "pipeline/lod_support.h"
#include <splat/splat_lod.h>
#include <storage/tiered_cache.h>
#include <utility/logger.h>
#include <algorithm>
#include <array>

namespace splat_transform::pipeline {
using io::Json;
void SplitTask::exec(const Json& config, TaskContext& context) const {
    auto data = context.take_splat(config);
    const auto count = data.size();
    const auto max_count = max_chunk_count(config);
    auto& logger = utility::logger();
    logger.info("loaded -> \"", config.at("input").get<std::string>(), '"');
    logger.info("block precision -> ", max_count);
    logger.info("splitting splat");
    auto elapsed = logger.time("split elapsed");
    constexpr std::array levels { splat::lod::SplatLevelParameters { 1.0f, 1.0f } };
    auto blocked = splat::lod::generate_blocked_lod(
        std::move(data), levels, count ? std::min(1.0f, static_cast<float>(max_count) / count) : 1, split_normal(config)
    );
    elapsed.finish();
    const auto ext = config.at("type").get<std::string>();
    std::vector<SingleFile> files;
    files.reserve(blocked.splats.size());
    for (size_t i = 0; i < blocked.splats.size(); ++i) {
        auto chunk = std::make_shared<splat::Splat>(std::move(blocked.splats[i]));
        chunk->demote_to_archive();
        storage::TieredCache::evict_current_if_over_budget();
        files.push_back({ "block_" + std::to_string(i) + "." + ext, std::move(chunk) });
    }
    context.set(config, std::move(files));
}
} // namespace splat_transform::pipeline
