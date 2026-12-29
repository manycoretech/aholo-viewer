#include <pipeline/tasks/flex_lod.h>
#include "pipeline/lod_support.h"
#include <storage/tiered_cache.h>
#include <utility/logger.h>
#include <algorithm>
#include <bit>
#include <cstring>
#include <limits>
#include <numeric>
#include <stdexcept>

namespace splat_transform::pipeline {
using io::Json;
void FlexLodTask::exec(const Json& config, TaskContext& context) const {
    auto data = context.take_splat(config);
    auto& logger = utility::logger();
    logger.info("loaded -> \"", config.at("input").get<std::string>(), '"');
    const size_t count = data.size();
    const auto target = target_count(data, config, 0.3f, std::numeric_limits<float>::infinity());
    auto cache = storage::TieredCache::current();
    auto scratch_reservation =
        cache->budget().reserve_compute(static_cast<uint64_t>(count) * (sizeof(float) + sizeof(uint32_t)));
    auto bytes = io::read_bytes(context.paths.resolve(config.at("scorePath").get<std::string>()));
    if (bytes.size() < count * sizeof(float)) {
        throw std::runtime_error("Score file is smaller than input splat count");
    }
    std::vector<float> scores(count);
    if (count) {
        if constexpr (std::endian::native == std::endian::little) {
            std::memcpy(scores.data(), bytes.data(), count * sizeof(float));
        } else {
            io::ByteReader reader(bytes);
            for (auto& value : scores) {
                value = reader.read<float>();
            }
        }
    }
    // Free raw score file bytes immediately after decoding scores.
    io::Bytes().swap(bytes);
    std::vector<uint32_t> indices(count);
    std::iota(indices.begin(), indices.end(), 0);
    if (target < count) {
        std::nth_element(
            indices.begin(), indices.begin() + static_cast<ptrdiff_t>(target), indices.end(),
            [&](uint32_t a, uint32_t b) { return scores[a] != scores[b] ? scores[a] > scores[b] : a < b; }
        );
        indices.resize(target);
        indices.shrink_to_fit();
    }
    std::vector<float>().swap(scores);
    scratch_reservation.shrink_to(static_cast<uint64_t>(target) * sizeof(uint32_t));
    if (target < count) {
        std::ranges::sort(indices);
    }
    if (config.contains("originalIndices")) {
        const auto path = context.paths.resolve(config.at("originalIndices").get<std::string>());
        if constexpr (std::endian::native == std::endian::little) {
            io::write_bytes(path, std::as_bytes(std::span(indices)));
        } else {
            io::Bytes output;
            output.reserve(indices.size() * sizeof(uint32_t));
            for (auto index : indices) {
                io::append(output, index);
            }
            io::write_bytes(path, output);
        }
        logger.info("original indices saved -> \"", path.string(), '"');
    }
    context.set(config, std::make_shared<splat::Splat>(std::move(data).select(indices)));
    logger.info("stored -> key=\"", config.at("output").get<std::string>(), '"');
}
} // namespace splat_transform::pipeline
