#include "lod_support.h"
#include "data_support.h"
#include <utility/logger.h>
#include <cmath>

namespace splat_transform::pipeline {
using io::Json;
float number(const Json& config, const char* key, float fallback) {
    return config.contains(key) && config.at(key).is_number() ? config.at(key).get<float>() : fallback;
}
size_t max_chunk_count(const Json& config) {
    return config.value<size_t>("maxChunkCounts", 400000);
}
splat::block::SplitNormal split_normal(const Json& config) {
    if (!config.contains("splitNormal")) {
        return splat::block::SplitNormal::None;
    }
    constexpr std::array<std::string_view, 4> NAMES { "none", "x", "y", "z" };
    return parse_enum<splat::block::SplitNormal>(config.at("splitNormal"), NAMES, "Invalid splitNormal");
}
size_t target_count(const splat::Splat& data, const Json& config, float ratio, float count) {
    ratio = number(config, "ratio", ratio);
    count = number(config, "counts", count);
    const auto target = std::min(std::ceil(data.size() * ratio), count);
    if (!std::isfinite(target) || target < 0 || target > data.size()) {
        throw std::runtime_error("Invalid LOD target count");
    }
    utility::logger().info(
        "expected -> ", static_cast<size_t>(target), '(', utility::fixed(target / data.size() * 100),
        "%) | ratio=", ratio, " counts=", utility::fixed(count, 0)
    );
    return static_cast<size_t>(target);
}
} // namespace splat_transform::pipeline
