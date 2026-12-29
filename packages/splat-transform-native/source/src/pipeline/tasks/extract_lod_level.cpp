#include <pipeline/tasks/extract_lod_level.h>
#include "pipeline/data_support.h"
#include <ankerl/unordered_dense.h>
#include <storage/tiered_cache.h>
#include <utility/logger.h>
#include <algorithm>

namespace splat_transform::pipeline {
void ExtractLodLevelTask::exec(const io::Json& config, TaskContext& context) const {
    const auto output = config.at("output").get<std::string>();
    const auto level = config.at("level").get<size_t>();
    const auto* bundle = std::get_if<std::vector<SingleFile>>(&context.input(config));
    if (!bundle) {
        throw std::runtime_error("ExtractLodLevel requires an in-memory LOD bundle");
    }
    const std::string* metadata = nullptr;
    ankerl::unordered_dense::map<std::string, splat::Splat*> chunks;
    for (const auto& file : *bundle) {
        if (file.name == "lod-meta.json") {
            metadata = std::get_if<std::string>(&file.content);
        } else if (const auto* data = std::get_if<SplatPtr>(&file.content)) {
            chunks.emplace(file.name, data->get());
        }
    }
    if (!metadata) {
        throw std::runtime_error("ExtractLodLevel lod-meta.json is missing");
    }
    const auto meta = io::Json::parse(*metadata);
    const auto levels = meta.at("levels").get<size_t>();
    const auto degree = std::min(meta.at("shDegree").get<uint32_t>(), splat::MAX_SH_DEGREE);
    if (level >= levels) {
        throw std::runtime_error("ExtractLodLevel level is out of range");
    }
    const auto& files = meta.at("files");
    const auto& tree = meta.at("tree");
    struct Range {
        splat::Splat* data;
        size_t offset;
        size_t count;
    };
    std::vector<Range> ranges;
    ranges.reserve(tree.size());
    ankerl::unordered_dense::map<splat::Splat*, size_t> last_use;
    size_t total = 0;
    for (const auto& node : tree) {
        const auto& ref = node.at("lods").at(level);
        auto* data = chunks.at(files.at(ref.at("file").get<size_t>()).get<std::string>());
        const auto offset = ref.at("offset").get<size_t>();
        const auto count = ref.at("count").get<size_t>();
        if (offset > data->size() || count > data->size() - offset) {
            throw std::runtime_error("ExtractLodLevel interval exceeds chunk bounds");
        }
        last_use[data] = ranges.size();
        total += count;
        ranges.push_back({ data, offset, count });
    }
    auto result = std::make_shared<splat::Splat>(total, degree);
    size_t dst_row = 0;
    for (size_t idx = 0; idx < ranges.size(); ++idx) {
        const auto& range = ranges[idx];
        if (range.count) {
            copy_partition_range(*range.data, range.offset, *result, dst_row, range.count, splat::ColHot);
            copy_partition_range(*range.data, range.offset, *result, dst_row, range.count, splat::ColShape);
            copy_partition_range(*range.data, range.offset, *result, dst_row, range.count, splat::ColColor);
            if (degree > 0) {
                copy_partition_range(*range.data, range.offset, *result, dst_row, range.count, splat::ColSH);
            }
            dst_row += range.count;
        }
        if (last_use[range.data] == idx) {
            range.data->demote_to_archive();
            storage::TieredCache::evict_current_if_over_budget();
        }
    }
    single_block(*result);
    context.set(config, std::move(result));
    utility::logger().info("extracted L", level, " -> \"", output, "\" count=", total, " SH=", degree);
}
} // namespace splat_transform::pipeline
