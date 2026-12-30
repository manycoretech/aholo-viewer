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
bool AutoLodTask::requires_gpu(const Json& config, const TaskContext& context) const {
    return splat::lod::requires_gpu(lod_backend(config, context.default_backend));
}
void AutoLodTask::exec(const Json& config, TaskContext& context) const {
    const auto backend = lod_backend(config, context.default_backend);
    const auto normal = split_normal(config);
    const auto input_name = config.at("input").get<std::string>();
    const auto output_name = config.at("output").get<std::string>();
    const auto& input_ptr = context.splat_ptr(config);
    auto& logger = utility::logger();
    logger.info("loaded -> \"", input_name, '"');
    const auto target = target_count(*input_ptr, config, 0.3f, std::numeric_limits<float>::infinity());
    auto data = context.take_splat(config);
    auto result = std::make_shared<splat::Splat>(
        splat::lod::generate_single_lod(std::move(data), target, normal, backend)
    );
    logger.info(
        "result -> ", result->size(), '(',
        utility::fixed(target ? static_cast<float>(result->size()) / target * 100 : 0.0f), "%)"
    );
    context.set(config, std::move(result), false);
    logger.info("stored -> key=\"", output_name, '"');
}
} // namespace splat_transform::pipeline
