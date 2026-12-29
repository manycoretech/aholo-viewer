#include <pipeline/tasks/auto_lod.h>
#include "pipeline/lod_support.h"
#include <splat/splat_lod.h>
#include <utility/logger.h>
#include <limits>
#include <memory>
#include <string>
#include <utility>

namespace splat_transform::pipeline {
using io::Json;
void AutoLodTask::exec(const Json& config, TaskContext& context) const {
    const auto normal = split_normal(config);
    const auto& input_ptr = context.splat_ptr(config);
    auto& logger = utility::logger();
    logger.info("loaded -> \"", config.at("input").get<std::string>(), '"');
    const auto target = target_count(*input_ptr, config, 0.3f, std::numeric_limits<float>::infinity());
    auto data = context.take_splat(config);
    auto result = std::make_shared<splat::Splat>(
        splat::lod::generate_single_lod(std::move(data), target, normal)
    );
    logger.info(
        "result -> ", result->size(), '(',
        utility::fixed(target ? static_cast<float>(result->size()) / target * 100 : 0.0f), "%)"
    );
    context.set(config, std::move(result), false);
    logger.info("stored -> key=\"", config.at("output").get<std::string>(), '"');
}
} // namespace splat_transform::pipeline
